/*
 * DKR_HOME_SOUND: host model of the way to the HOME menu with the sound callback's helper on core 1 (DKR_NDSP_CORE,
 * port/src/audio/sound_home.h). Threads stand in for the 3DS ones:
 *  - the ndsp thread: one DSP frame each 5 ms; reads whether it may hand over (the system core's share), sometimes
 *    pre-empted right after that read, then hands the callback to the helper and waits for it;
 *  - the helper: works 1-3 ms a callback, sometimes 15 ms (a slow one), and makes no progress while the share is gone
 *    (5% on a 3DS: starved);
 *  - the way to HOME (main): stops hand-overs, waits, drops the share, then the DSP's sleep, which needs the ndsp thread
 *    to hand the DSP another frame within 200 ms (libctru's ndspFinalize waits for the DSP's answer for ever).
 * 300 HOME presses at random moments. Expected, as 0.3: from the start of the way to HOME until the DSP is awake every
 * callback runs inline (hold bit 4, after the one in flight is done: sound_home_enter/settle): no hand-over starts
 * then, and no freeze. Rule K6: --break (build 16's blind 10 ms sleep) and --break-inline (the hold without waiting
 * for the hand-over in flight) must each report at least one freeze. Exit status 0 when the run
 * comes out as it should.
 *   gcc -Wall -Werror -std=gnu99 -pthread -Iport/src -o sound_home_test port/tools/sound_home_test.c
 */
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "audio/sound_home.h"

static volatile int sShare = 80;   // The system core's share for the application (0: gone)
static volatile int sAway;         // Build 16's flag: no hand-over once set (plat_3ds_syscore_share returns 0)
static volatile int sInFlight, sHold;
static volatile int sFrames, sStop, sHandOvers;
static int sBreak;        // --break: build 16's blind 10 ms sleep (no handshake, no inline)
static int sNoSettle;     // --break-inline: the inline hold set, but a hand-over in flight not waited for
static volatile int sSettled, sHandOversHeld; // The way to HOME has waited; hand-overs that started after that
static sem_t sGo, sDone;
static volatile int sWorkUs;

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

static void *helper(void *unused) {
    (void) unused;
    for (;;) {
        int left;
        sem_wait(&sGo);
        if (sStop) {
            return NULL;
        }
        for (left = sWorkUs; left > 0;) {
            sleep_us(100);
            if (sShare > 0) { // Starved while the share is gone
                left -= 100;
            }
        }
        sem_post(&sDone);
    }
}

static void *ndsp(void *unused) {
    unsigned int r = 99u;
    (void) unused;
    while (!sStop) {
        int mayHand = 1;
        r = r * 1103515245u + 12345u;
        if (!sBreak) {
            mayHand = sound_home_enter(&sInFlight, &sHold);
        }
        if (mayHand && !sAway && sShare >= 30) {
            if ((r >> 16) % 4 == 0) {
                sleep_us(3000); // Pre-empted between the share's read and the hand-over
            }
            if (sSettled) {
                sHandOversHeld++; // Started after the way to HOME waited for the one in flight: not inline
            }
            sWorkUs = (r >> 20) % 16 == 0 ? 15000 : 1000 + (int) ((r >> 8) % 2000);
            sem_post(&sGo);
            sem_wait(&sDone);
            sHandOvers++;
        }
        if (!sBreak) {
            sound_home_leave(&sInFlight);
        }
        sFrames++;
        sleep_us(5000); // The DSP's next frame
    }
    return NULL;
}

int main(int argc, char **argv) {
    pthread_t th, tn;
    int press, freezes = 0, stillWaiting = 0;
    sBreak = argc > 1 && strcmp(argv[1], "--break") == 0;
    sNoSettle = argc > 1 && strcmp(argv[1], "--break-inline") == 0;
    sem_init(&sGo, 0, 0);
    sem_init(&sDone, 0, 0);
    pthread_create(&th, NULL, helper, NULL);
    pthread_create(&tn, NULL, ndsp, NULL);
    for (press = 0; press < 300; press++) {
        int before, waited = 0;
        sleep_us(2000 + rnd(9000)); // Playing, then HOME at a random moment
        if (sBreak) {
            // Build 16 (plat_3ds_quit_point): hand-overs stop, a blind 10 ms sleep, then the share drops to 5%.
            sAway = 1;
            sleep_us(10000);
        } else {
            // plat_3ds_pause_renderer(1) -> plat_audio_home_inline(1): every callback inline from now (hold bit 4),
            // after the one in flight (if any) is done. Then the renderer stops and quit_point's own settle (bit 1).
            __sync_fetch_and_or(&sHold, 4);
            if (!sNoSettle && sound_home_settle(&sInFlight, 100, sleep_1ms) < 0) {
                stillWaiting++;
            }
            sSettled = 1;
            sleep_us(rnd(3000)); // The renderer reaches its stop
            __sync_fetch_and_or(&sHold, 1);
            if (!sNoSettle && sound_home_settle(&sInFlight, 100, sleep_1ms) < 0) {
                stillWaiting++;
            }
        }
        sShare = 0;
        // The DSP's sleep (ndsp's hook): another frame must be handed to the DSP.
        before = sFrames;
        while (sFrames == before && waited < 200) {
            sleep_us(1000);
            waited++;
        }
        if (sFrames == before) {
            freezes++;
        }
        // Back from HOME: the share returns (and a frozen model is freed to go on).
        sShare = 80;
        sAway = 0;
        sleep_us(rnd(3000)); // The DSP wakes, the game goes on: the helper again
        sSettled = 0;
        __sync_fetch_and_and(&sHold, ~5);
    }
    sStop = 1;
    sem_post(&sGo);
    pthread_join(tn, NULL);
    pthread_join(th, NULL);
    printf("sound home%s: 300 HOME presses, %d hand-overs (%d started after the way to HOME waited), %d froze in the DSP's "
           "sleep, %d settles timed out\n",
           sBreak      ? " (K6: build 16's blind 10 ms sleep)"
           : sNoSettle ? " (K6: inline for HOME without waiting for the hand-over in flight)"
                       : " (inline for HOME, as 0.3)",
           sHandOvers, sHandOversHeld, freezes, stillWaiting);
    if (sBreak || sNoSettle) {
        if (freezes == 0) {
            printf("FAIL: the K6 break was not reported\n");
            return 1;
        }
        printf("ok: the break reported %d freeze(s)\n", freezes);
        return 0;
    }
    if (freezes != 0 || stillWaiting != 0 || sHandOversHeld != 0) {
        printf("FAIL\n");
        return 1;
    }
    printf("ok\n");
    return 0;
}
