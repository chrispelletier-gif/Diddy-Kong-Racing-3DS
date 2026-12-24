#ifndef SCREEN_HOME_H
#define SCREEN_HOME_H
/*
 * DKR_HOME_BOTTOM (default 1 on both consoles; 0 = builds up to 22): the bottom screen is one buffer the CPU draws
 * into while it is shown, and the system takes its picture of it on the way to the HOME menu. A copy to the screen
 * under way then came out half old, half new. plat_3ds.c holds the copies from before the renderer is stopped until
 * the game is back:
 *  - a copy counts itself in before it reads the hold (screen_home_enter), and the way to the HOME menu sets the hold
 *    before it waits for the count to reach 0 (screen_home_settle), so no copy runs or starts once that has returned 0
 *    or more;
 *  - an area whose copy was held is kept in `missed`, and drawn once the game is back (screen_home_release).
 * No lock is taken and the wait has a limit, so HOME cannot hang on it. Model with threads: tools/bottom_home_test.c.
 */
typedef struct ScreenHome {
    volatile int hold;        // On the way to the HOME menu or sleep, and there
    volatile int copying;     // Copies to the screen under way
    volatile unsigned missed; // Areas (bits) whose copy was held
} ScreenHome;

/* Before an area is copied to the screen: nonzero if it may be, and then screen_home_leave must follow. */
static inline int screen_home_enter(ScreenHome *s, int area) {
    __sync_fetch_and_add(&s->copying, 1); // (A full barrier: counted in before the hold is read)
    if (!s->hold) {
        return 1;
    }
    __sync_fetch_and_or(&s->missed, 1u << area);
    __sync_fetch_and_sub(&s->copying, 1);
    return 0;
}

static inline void screen_home_leave(ScreenHome *s) {
    __sync_fetch_and_sub(&s->copying, 1);
}

/* After the hold is set: the milliseconds waited for a copy under way, or -1 if it still was after maxMs. */
static inline int screen_home_settle(ScreenHome *s, int maxMs, void (*sleepMs)(void)) {
    int ms = 0;
    __sync_synchronize();
    while (s->copying != 0) {
        if (ms >= maxMs) {
            return -1;
        }
        sleepMs();
        ms++;
    }
    return ms;
}

/* The areas held so far, to be drawn again; the caller draws them. Nothing while the hold is on. */
static inline unsigned screen_home_take(ScreenHome *s) {
    return s->hold ? 0 : __sync_lock_test_and_set(&s->missed, 0);
}

#endif
