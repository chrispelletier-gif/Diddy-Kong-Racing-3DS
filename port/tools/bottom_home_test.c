/*
 * DKR_HOME_BOTTOM: host model of the bottom screen on the way to the HOME menu (port/src/plat/screen_home.h). Threads
 * stand in for the 3DS ones: the screen's thread draws changed areas and copies each, line by line, into the one buffer
 * that is shown (plat_3ds.c screen_thread, screen_copy); another thread keeps changing the areas, as the game and the
 * watchdog's status lines do; the way to the HOME menu holds the copies, waits, and reads the buffer as the system's
 * capture does, twice, as the first copy can be whole by luck. 300 HOME presses at random moments. Expected: every
 * area whole and the same in both captures, and after the way back the newest picture of every area on the screen.
 * Rule K6, each must report: --break (no hold, as build 22), --break-settle (a copy under way not waited for),
 * --break-missed (areas held in mid-pass not drawn again). Exit status 0 when the run comes out as it should.
 *   gcc -Wall -Werror -std=gnu99 -pthread -Iport/src -o /tmp/t port/tools/bottom_home_test.c && /tmp/t
 */
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "plat/screen_home.h"

#define AREAS 3
#define LINES 40
static ScreenHome sHome;
static volatile int sShown[AREAS][LINES]; // The buffer on screen
static volatile int sWant[AREAS];         // Each area's newest picture
static volatile unsigned sChanges;
static volatile int sGo, sStop, sQuiet;
static int sDropMissed;
static unsigned int sRand = 7u;

static unsigned int rnd(unsigned int n) {
    sRand = sRand * 1103515245u + 12345u;
    return (sRand >> 16) % n;
}
static void sleep_us(long us) {
    struct timespec t = { us / 1000000, (us % 1000000) * 1000 };
    nanosleep(&t, NULL);
}
static void sleep_1ms(void) {
    sleep_us(1000);
}

static void *screen_thread(void *unused) {
    (void) unused;
    while (!sStop) {
        unsigned changes, missed;
        int area, i;
        if (!__sync_lock_test_and_set(&sGo, 0)) {
            sleep_us(50);
            continue;
        }
        if (sHome.hold) {
            continue;
        }
        missed = screen_home_take(&sHome);
        changes = __sync_lock_test_and_set(&sChanges, 0) | (sDropMissed ? 0 : missed);
        for (area = 0; area < AREAS; area++) {
            int picture = sWant[area];
            if (!(changes & (1u << area))) {
                continue;
            }
            sleep_us(100); // bs_draw
            if (screen_home_enter(&sHome, area)) {
                for (i = 0; i < LINES; i++) {
                    sShown[area][i] = picture;
                    if (i % 8 == 0) {
                        sleep_us(60);
                    }
                }
                screen_home_leave(&sHome);
            }
        }
    }
    return NULL;
}

static void *change_thread(void *unused) {
    unsigned int n = 0;
    (void) unused;
    while (!sStop) {
        if (!sQuiet) {
            int area = n++ % AREAS;
            __sync_fetch_and_add(&sWant[area], 1);
            __sync_fetch_and_or(&sChanges, 1u << area);
            sGo = 1;
        }
        sleep_us(300);
    }
    return NULL;
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "";
    int noHold = strcmp(mode, "--break") == 0, noSettle = strcmp(mode, "--break-settle") == 0;
    int trip, torn = 0, moved = 0, late = 0, old = 0, bad;
    pthread_t a, b;
    sDropMissed = strcmp(mode, "--break-missed") == 0;
    if (mode[0] != '\0' && !noHold && !noSettle && !sDropMissed) {
        printf("unknown mode %s\n", mode);
        return 1;
    }
    pthread_create(&a, NULL, screen_thread, NULL);
    pthread_create(&b, NULL, change_thread, NULL);
    for (trip = 0; trip < 300; trip++) {
        int seen[2][AREAS][LINES], look, area, i, tornNow = 0, oldNow = 0;
        sleep_us(500 + rnd(3000));
        sHome.hold = !noHold;
        sQuiet = trip & 1; // (Every other trip nothing changes while away, so only a held area is left to draw)
        if (!noSettle && !noHold) {
            late += screen_home_settle(&sHome, 200, sleep_1ms) < 0;
        }
        for (look = 0; look < 2; look++) {
            for (area = 0; area < AREAS; area++) {
                for (i = 0; i < LINES; i++) {
                    seen[look][area][i] = sShown[area][i];
                    tornNow |= seen[look][area][i] != seen[look][area][0];
                }
            }
            sleep_us(1000);
        }
        torn += tornNow;
        moved += memcmp(seen[0], seen[1], sizeof(seen[0])) != 0;
        // Back: nothing new changes now, so only what was noted or held is left to draw.
        sQuiet = 1;
        sleep_us(500);
        sHome.hold = 0;
        sGo = 1; // screen_home_end
        for (look = 0; look < 40; look++) { // (Drawn within 40 ms)
            sleep_us(1000);
            oldNow = 0;
            for (area = 0; area < AREAS; area++) {
                oldNow |= sShown[area][0] != sWant[area] || sShown[area][LINES - 1] != sWant[area];
            }
            if (!oldNow) {
                break;
            }
        }
        old += oldNow;
        sQuiet = 0;
    }
    sStop = 1;
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    printf("bottom screen: 300 HOME presses, %d captured half drawn, %d changed during the capture, "
           "%d waits timed out, %d old pictures left after the way back\n", torn, moved, late, old);
    bad = torn + moved + late + old;
    if (mode[0] != '\0') {
        printf(bad ? "ok: the break was reported\n" : "FAILED: the break was not reported\n");
        return bad ? 0 : 1;
    }
    printf(bad ? "FAILED\n" : "ok\n");
    return bad ? 1 : 0;
}
