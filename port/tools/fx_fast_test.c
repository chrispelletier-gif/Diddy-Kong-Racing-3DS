/*
 * U2: checks fx_process_fast (src/audio/fx_fast.inc, DKR_FX_FAST) against fx_process (src/audio/fx_ref.inc), the N64
 * reverb as the port ran it, in qemu-arm's ARM11 (the Old 3DS's CPU), with voices.c's flags. Freestanding: Linux
 * system calls only, no libc.
 *
 *   arm-none-eabi-gcc -O3 -march=armv6k -mtune=mpcore -mfloat-abi=hard -mfpu=vfp -marm -fno-math-errno \
 *       -funsigned-char -fno-strict-aliasing -fwrapv -fno-common -fno-stack-protector -nostdlib -static \
 *       -Wl,-Ttext-segment=0x400000 -Isrc/audio -o fx_fast_test tools/fx_fast_test.c -lgcc
 *   qemu-arm -cpu arm11mpcore ./fx_fast_test        (from port/)
 *
 * Two copies of a reverb, one run with each, get the same sends frame after frame; after every frame the returns and
 * the whole state (delay line with guard zones on both sides, write position, each section's chorus value,
 * resampler fraction and delay, low pass state) must be identical. Cases: the game's two reverbs as alFxNew builds
 * them at the 3DS's rate (bus 0 custom with a chorus section, bus 1 big room), then random networks: 1 to 8
 * sections, any coefficients (0 and -32768 included), chorus and low pass on any section, taps at 0 (the old code's
 * buffer swap), at the line's end and past it, frames of 1 to 256 samples, sends silent, quiet, loud and past 16 bit.
 * Prints "fx fast: N frames checked, M differ" and exits 1 if any differ. FX_FAST_BREAK=1 (rule K6) leaves out the
 * fast version's first feed back write (sFxFastBreak, as DKR_FX_FAST_CHECK=2), so the test must report differences.
 * FX_FAST_BENCH=ref or =fast instead runs only that version on the game's reverbs (2 x 100 frames of 160 samples),
 * for counting instructions: qemu-arm -one-insn-per-tb -d exec,nochain ... 2>&1 | grep -c Trace.
 */
#include <stddef.h>
#include <stdint.h>

typedef int16_t s16;
typedef int32_t s32;
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef float f32;

/* ---- freestanding bits (kept from being turned back into calls to themselves) ---- */
#define NO_LIBCALL __attribute__((optimize("no-tree-loop-distribute-patterns")))
NO_LIBCALL void *memcpy(void *d, const void *s, unsigned n) {
    u8 *dd = d;
    const u8 *ss = s;
    while (n--) {
        *dd++ = *ss++;
    }
    return d;
}
NO_LIBCALL void *memset(void *d, int c, unsigned n) {
    u8 *dd = d;
    while (n--) {
        *dd++ = (u8) c;
    }
    return d;
}
unsigned strlen(const char *s) {
    unsigned n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}
int memcmp(const void *a, const void *b, unsigned n) {
    const u8 *x = a, *y = b;
    for (; n; n--, x++, y++) {
        if (*x != *y) {
            return *x < *y ? -1 : 1;
        }
    }
    return 0;
}
static void sys_write(const char *s, int n) {
    register int r0 __asm__("r0") = 1;
    register const char *r1 __asm__("r1") = s;
    register int r2 __asm__("r2") = n;
    register int r7 __asm__("r7") = 4;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
}
static void sys_exit(int code) {
    register int r0 __asm__("r0") = code;
    register int r7 __asm__("r7") = 1;
    __asm__ volatile("svc 0" : : "r"(r0), "r"(r7));
    for (;;) {
    }
}
static void puts_(const char *s) {
    int n = 0;
    while (s[n]) {
        n++;
    }
    sys_write(s, n);
}
static void putu(u32 v) {
    char b[12];
    int n = 11;
    b[n] = 0;
    do {
        b[--n] = (char) ('0' + v % 10);
        v /= 10;
    } while (v);
    puts_(b + n);
}
static u32 sRng = 0x2468ace1u;
static u32 rnd(void) {
    sRng ^= sRng << 13;
    sRng ^= sRng >> 17;
    sRng ^= sRng << 5;
    return sRng;
}

/* ---- the reverb's types (include/audio_internal.h, the fields fx_process uses) ---- */
typedef s16 POLEF_STATE[4];
typedef struct {
    f32 delta;
} ALResampler;
typedef struct {
    s16 fc;
    s16 fgain;
    union {
        s16 fccoef[16];
        int64_t force_aligned;
    } fcvec;
    POLEF_STATE *fstate;
    s32 first;
} ALLowPass;
typedef struct {
    u32 input;
    u32 output;
    s16 ffcoef;
    s16 fbcoef;
    s16 gain;
    f32 rsinc;
    f32 rsval;
    s32 rsdelta;
    f32 rsgain;
    ALLowPass *lp;
    ALResampler *rs;
} ALDelay;
typedef struct {
    s16 *base;
    s16 *input;
    u32 length;
    ALDelay *delay;
    u8 section_count;
} ALFx;

static inline s16 clamp_s16(s32 v) {
    if (v < -0x8000) {
        return -0x8000;
    }
    if (v > 0x7FFF) {
        return 0x7FFF;
    }
    return (s16) v;
}
static u8 alFXEnabled = 1;

#include "fx_ref.inc"
#include "fx_fast.inc"

/* ---- two reverbs with the same network ---- */
#define MAX_SECTIONS 8
#define MAX_LINE 12000
#define GUARD 2048
typedef struct {
    ALFx fx;
    ALDelay delay[MAX_SECTIONS];
    ALLowPass lp[MAX_SECTIONS];
    ALResampler rs[MAX_SECTIONS];
    POLEF_STATE lpState[MAX_SECTIONS];
    s16 mem[GUARD + MAX_LINE + GUARD];
} Reverb;

static Reverb sRev[2];
static u32 sFrames, sDiffer;

/* Builds sRev[0] from a network description, then copies it to sRev[1] with its own pointers. */
static void reverb_copy(void) {
    Reverb *a = &sRev[0], *b = &sRev[1];
    s32 i;
    memcpy(b, a, sizeof(Reverb));
    b->fx.base = b->mem + GUARD;
    b->fx.input = b->fx.base + (a->fx.input - a->fx.base);
    b->fx.delay = b->delay;
    for (i = 0; i < MAX_SECTIONS; i++) {
        b->delay[i].lp = a->delay[i].lp ? &b->lp[i] : 0;
        b->delay[i].rs = a->delay[i].rs ? &b->rs[i] : 0;
        b->lp[i].fstate = &b->lpState[i];
    }
}

static void reverb_init(u32 length, s32 sections) {
    Reverb *a = &sRev[0];
    s32 i;
    memset(a, 0, sizeof(Reverb));
    a->fx.base = a->mem + GUARD;
    a->fx.input = a->fx.base;
    a->fx.length = length;
    a->fx.delay = a->delay;
    a->fx.section_count = (u8) sections;
    for (i = 0; i < MAX_SECTIONS; i++) {
        a->lp[i].fstate = &a->lpState[i];
    }
}

/* _init_lpfilter's coefficients for a cut-off (drvrnew.c), as far as fx_process uses them. */
static void set_lp(ALDelay *d, ALLowPass *lp, s16 fc) {
    s32 timeConstant = (fc * 16384) >> 15;
    lp->fc = fc;
    lp->fgain = (s16) (16384 - timeConstant);
    lp->fcvec.fccoef[8] = (s16) timeConstant;
    lp->first = 1;
    d->lp = lp;
}

static void set_chorus(ALDelay *d, ALResampler *rs, f32 rsinc, f32 rsgain) {
    d->rsinc = rsinc;
    d->rsgain = rsgain;
    d->rsval = 1.0f;
    d->rsdelta = 0;
    rs->delta = 0;
    d->rs = rs;
}

static void section(s32 i, u32 in, u32 out, s16 ff, s16 fb, s16 gain) {
    ALDelay *d = &sRev[0].delay[i];
    d->input = in;
    d->output = out;
    d->ffcoef = ff;
    d->fbcoef = fb;
    d->gain = gain;
}

/* The game's reverbs at the 3DS's rate (host dump of alFxNew's output, Whale Bay). */
static void game_reverb(int bus) {
    if (bus == 0) {
        reverb_init(9264, 5);
        section(0, 0, 240, -9830, 9830, 0);
        section(1, 240, 472, -9830, 9830, 11140);
        set_lp(&sRev[0].delay[1], &sRev[0].lp[1], 5000);
        section(2, 1184, 3800, -16384, 16384, 4587);
        set_lp(&sRev[0].delay[2], &sRev[0].lp[2], 5000);
        section(3, 4752, 8312, -16384, 16384, 4587);
        set_lp(&sRev[0].delay[3], &sRev[0].lp[3], 5000);
        section(4, 0, 8784, -13000, 13000, 0);
        set_lp(&sRev[0].delay[4], &sRev[0].lp[4], 7000);
        set_chorus(&sRev[0].delay[4], &sRev[0].rs[4], 3.4e-5f, 0.5f * 8784 / 173.0f / 10.0f);
    } else {
        reverb_init(5936, 4);
        section(0, 0, 3920, -9830, 9830, 0);
        section(1, 1304, 3208, -3276, 3276, 16383);
        section(2, 3920, 5400, -3276, 3276, 16383);
        section(3, 0, 5584, 0, 8000, 0);
        set_lp(&sRev[0].delay[3], &sRev[0].lp[3], 5000);
    }
}

static s16 rnd_coef(void) {
    switch (rnd() % 8) {
        case 0:
            return 0;
        case 1:
            return -32768;
        case 2:
            return 32767;
        default:
            return (s16) rnd();
    }
}

static void random_reverb(void) {
    u32 length = 300 + rnd() % (MAX_LINE - 300);
    s32 sections = 1 + rnd() % MAX_SECTIONS, i;
    reverb_init(length, sections);
    for (i = 0; i < sections; i++) {
        u32 in = (rnd() % 4 == 0) ? 0 : rnd() % length;
        u32 out = (rnd() % 6 == 0) ? 0 : (rnd() % 6 == 0) ? length : rnd() % (length + 1);
        section(i, in, out, rnd_coef(), rnd_coef(), rnd_coef());
        if (rnd() % 2) {
            set_lp(&sRev[0].delay[i], &sRev[0].lp[i], (s16) (rnd() % 32768));
        }
        // A chorus as alFxNew makes one: depth = cents / 173123 * (output - input), cents up to 20000. (A depth near
        // the delay's length, which no reverb has, makes both versions read before their resampling buffer and
        // convert out of range floats: undefined in the old code too, so not compared.)
        if (out > in + 16 && rnd() % 3 == 0) {
            set_chorus(&sRev[0].delay[i], &sRev[0].rs[i], (f32) (rnd() % 1000) * 1e-6f,
                       (f32) (rnd() % 20000) / 173123.0f * (f32) (out - in));
        }
    }
    // Mid-race: the line already holds sound.
    if (rnd() % 2) {
        for (i = 0; i < (s32) length; i++) {
            sRev[0].fx.base[i] = (s16) rnd();
        }
        sRev[0].fx.input = sRev[0].fx.base + rnd() % (length + 1);
    }
    for (i = 0; i < GUARD; i++) {
        sRev[0].mem[i] = (s16) rnd();
        sRev[0].mem[GUARD + length + i] = (s16) rnd();
    }
}

static int sends[2][256];

static void make_sends(s32 count, s32 level) {
    s32 i, c;
    for (c = 0; c < 2; c++) {
        for (i = 0; i < count; i++) {
            u32 v = rnd();
            switch (level) {
                case 0:
                    sends[c][i] = 0;
                    break;
                case 1:
                    sends[c][i] = (s32) (v % 129) - 64;
                    break;
                case 2:
                    sends[c][i] = (s16) v;
                    break;
                default:
                    sends[c][i] = (s32) (v % 200001) - 100000;
                    break;
            }
        }
    }
}

static u32 state_differ(void) {
    Reverb *a = &sRev[0], *b = &sRev[1];
    u32 n = 0;
    s32 i;
    n += memcmp(a->mem, b->mem, sizeof(a->mem)) != 0;
    n += (a->fx.input - a->fx.base) != (b->fx.input - b->fx.base);
    for (i = 0; i < a->fx.section_count; i++) {
        n += memcmp(&a->delay[i].rsval, &b->delay[i].rsval, sizeof(f32)) != 0;
        n += a->delay[i].rsdelta != b->delay[i].rsdelta;
        n += memcmp(&a->rs[i].delta, &b->rs[i].delta, sizeof(f32)) != 0;
        n += a->lp[i].first != b->lp[i].first;
        n += memcmp(a->lpState[i], b->lpState[i], sizeof(POLEF_STATE)) != 0;
    }
    return n;
}

static const f32 kRateScale = 32728.0f / 22050.0f;

/* One frame through both; returns whether anything differs. */
static int one_frame(s32 count, s32 level) {
    static int l0[256], r0[256], l1[256], r1[256];
    u32 n = 0;
    s32 i;
    make_sends(count, level);
    memcpy(l0, sends[0], count * sizeof(int));
    memcpy(r0, sends[1], count * sizeof(int));
    memcpy(l1, sends[0], count * sizeof(int));
    memcpy(r1, sends[1], count * sizeof(int));
    fx_process(&sRev[0].fx, l0, r0, count, kRateScale);
    fx_process_fast(&sRev[1].fx, l1, r1, count, kRateScale);
    for (i = 0; i < count; i++) {
        n += l0[i] != l1[i];
        n += r0[i] != r1[i];
    }
    n += state_differ();
    sFrames++;
    sDiffer += n != 0;
    return n != 0;
}

static void run_network(s32 frames, int fixedCount) {
    s32 f, level = rnd() % 4;
    reverb_copy();
    for (f = 0; f < frames; f++) {
        s32 count = fixedCount ? 160 : 1 + rnd() % FX_MAX;
        if (rnd() % 16 == 0) {
            level = rnd() % 4;
        }
        if (one_frame(count, level)) {
            return; // once a copy differs, the rest of this network would too
        }
    }
}

static int sBreak, sBench;

static void test_main(void) {
    s32 n, bus;
    sFxFastBreak = sBreak;
    if (sBench) {
        static int l[160], r[160];
        for (bus = 0; bus < 2; bus++) {
            game_reverb(bus);
            for (n = 0; n < 100; n++) {
                make_sends(160, 2);
                memcpy(l, sends[0], sizeof(l));
                memcpy(r, sends[1], sizeof(r));
                if (sBench == 1) {
                    fx_process(&sRev[0].fx, l, r, 160, kRateScale);
                } else {
                    fx_process_fast(&sRev[0].fx, l, r, 160, kRateScale);
                }
            }
        }
        puts_(sBench == 1 ? "fx bench: ref\n" : "fx bench: fast\n");
        sys_exit(0);
    }
    for (bus = 0; bus < 2; bus++) {
        game_reverb(bus);
        run_network(4000, 1);
    }
    for (n = 0; n < 3000; n++) {
        random_reverb();
        run_network(40, n & 1);
    }
    alFXEnabled = 0;
    random_reverb();
    run_network(20, 0);
    puts_("fx fast: ");
    putu(sFrames);
    puts_(" frames checked, ");
    putu(sDiffer);
    puts_(sBreak ? " differ (broken on purpose: first feed back write left out)\n" : " differ\n");
    sys_exit(sDiffer != 0);
}

/* Entry: the stack is set up by the kernel; the environment holds FX_FAST_BREAK=1 / FX_FAST_BENCH=... */
static int env_is(char **envp, const char *want) {
    for (; *envp; envp++) {
        const char *s = *envp, *t = want;
        while (*t && *s == *t) {
            s++, t++;
        }
        if (!*t && !*s) {
            return 1;
        }
    }
    return 0;
}
void __attribute__((used)) c_start(u32 *sp) {
    int argc = (int) sp[0];
    char **envp = (char **) &sp[argc + 2];
    sBreak = env_is(envp, "FX_FAST_BREAK=1");
    sBench = env_is(envp, "FX_FAST_BENCH=ref") ? 1 : env_is(envp, "FX_FAST_BENCH=fast") ? 2 : 0;
    test_main();
}
__asm__(".global _start\n_start:\n\tmov r0, sp\n\tbic sp, sp, #7\n\tbl c_start\n");
