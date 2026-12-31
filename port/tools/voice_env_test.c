/*
 * DKR_ENV_ATTACK (port/src/audio/voices.c): the DSP voices' envelopes against the N64's, which follows every volume
 * change at its own sample. The port moves its ramps once a DSP frame (about 108 synthesizer samples), so at each frame
 * a voice's gain must lie within what the N64's envelope passes through from one frame before to one frame after.
 *
 * The notes are instrument 105's (Frosty Village's chimes: 1 ms attack to 127, 0.4 s decay to 30), 115's, one with no
 * attack and one with a long attack, each at every offset of the note against the DSP's frames, released early and
 * late.
 *
 * Rule K6: run with DKR_ENV_ATTACK=0 (the old way) it must fail, the two chimes with a strike 1-2% of the N64's.
 *
 * From the repository's top folder, after the assets are built (the include paths are the host build's):
 *   gcc -m32 -msse2 -mfpmath=sse -O2 -funsigned-char -fno-strict-aliasing -fwrapv -std=gnu99 -nostdinc \
 *       -isystem "$(gcc -print-file-name=include)" -I. -Iinclude -Iinclude/libc -Iinclude/PR -Iinclude/sys -Isrc \
 *       -Ilibultra -Ilibultra/src/audio -Iport/include -Iport/src -DTARGET_PORT=1 -DNON_MATCHING=1 -DAVOID_UB=1 \
 *       -D_LANGUAGE_C -D_FINALROM -DNDEBUG -DF3DDKR_GBI -DVERSION_us_v77 -DBUILD_VERSION=VERSION_G \
 *       '-DBUILD_VERSION_STRING="2.0G"' -D_MIPS_SZLONG=32 -Wl,--unresolved-symbols=ignore-all -no-pie \
 *       -o /tmp/voice_env_test port/tools/voice_env_test.c -lm && /tmp/voice_env_test
 */
#include "../src/audio/voices.c"

int printf(const char *format, ...);
char *getenv(const char *name);

/* What voices.c needs from the rest of the port. */
static unsigned sTestFrame;
static f32 sTestGain[PV_CHANNELS]; /* the left output's */

int plat_switch(const char *name, int fallback) {
    const char *value = getenv(name);
    return value != NULL ? value[0] - '0' : fallback;
}
const char *plat_getenv(const char *name) {
    return getenv(name);
}
int plat_sem_try_wait(PlatSem *sem) {
    return 1;
}
void plat_sem_wait(PlatSem *sem) {
}
void plat_sem_post(PlatSem *sem) {
}
void plat_log(const char *format, ...) {
}
unsigned pv_backend_frames(void) {
    return sTestFrame;
}
void pv_backend_play(int channel, const s16 *head, unsigned headSamples, const s16 *loop, unsigned loopSamples,
                     float rate, const float mix[PV_MIX_COUNT]) {
    sTestGain[channel] = mix[PV_MIX_FRONT_LEFT];
}
void pv_backend_set_mix(int channel, const float mix[PV_MIX_COUNT]) {
    sTestGain[channel] = mix[PV_MIX_FRONT_LEFT];
}
void pv_backend_stop(int channel) {
    sTestGain[channel] = 0;
}
void pv_backend_set_rate(int channel, float rate) {
}

typedef struct {
    const char *name;
    s32 attack, decay, release; /* synthesizer samples, as _timeToSamples rounds them (a multiple of 16) */
    s16 full, decayed;
} Note;

static const Note sNotes[] = {
    { "105, Frosty Village's chimes", 16, 8816, 64, 21319, 5036 },
    { "115", 16, 3392, 64, 21319, 4700 },
    { "no attack, decay", 0, 6608, 64, 21319, 8393 },
    { "0.1 s attack, decay", 2192, 6608, 64, 21319, 8393 },
};

/* The N64's gain t samples after the note's start. */
static double exact(const Note *n, double t, double off) {
    double v, e = t < off ? t : off;
    if (t < 0) {
        return 0;
    }
    if (e < n->attack) {
        v = n->full * e / n->attack;
    } else if (e < n->attack + n->decay) {
        v = n->full + (double) (n->decayed - n->full) * (e - n->attack) / n->decay;
    } else {
        v = n->decayed;
    }
    if (t > off) {
        v = (t - off >= n->release) ? 0 : v * (1 - (t - off) / n->release);
    }
    return v;
}

static void post(s32 type, s64 time, s16 volume, s32 samples, const Sample *sample) {
    Event ev;
    bzero(&ev, sizeof(ev));
    ev.type = type;
    ev.time = time;
    ev.volume = volume;
    ev.samples = samples;
    ev.sample = sample;
    ev.pan = 64;
    ev.pitch = 1.0f;
    post_event(&ev);
}

int main(void) {
    static s16 pcm[16];
    static Sample sample;
    const double frame = (double) PV_FRAME_SAMPLES * 22050 / PV_OUTPUT_RATE;
    const double scale = sEqPower[64] / 32767.0 * sEqPower[0] / 32768.0 / 32768.0;
    static const s32 offs[] = { 32, 368, 3168, 12000 };
    s32 i, o, phase, k, wrong = 0, checks = 0;

    sample.loop = pcm;
    sample.loopCount = 16;
    sActive = TRUE;
    sSynthRate = 22050;
    sClockStarted = TRUE;
    for (i = 0; i < (s32) (sizeof(sNotes) / sizeof(sNotes[0])); i++) {
        const Note *n = &sNotes[i];
        s32 noteWrong = 0;
        double worstPeak = 1.0;
        for (o = 0; o < (s32) (sizeof(offs) / sizeof(offs[0])); o++) {
            for (phase = 0; phase < 108; phase++) {
                s64 start = 1000 + phase;
                double peak = 0, exactPeak = 0;
                if (offs[o] < n->attack) {
                    continue; // a release in the attack cancels the decay, another case
                }
                sTestFrame = 0;
                sEventCount = 0;
                bzero(sVoices, sizeof(sVoices));
                sTestGain[0] = 0;
                post(EV_START, start, n->full, n->attack, &sample);
                if (offs[o] > n->attack) {
                    post(EV_VOLUME, start + n->attack, n->decayed, n->decay, NULL);
                }
                post(EV_VOLUME, start + offs[o], 0, n->release, NULL);
                for (k = 0; k < 140; k++) {
                    double now, t, lo = 1e9, hi = 0, gain;
                    sTestFrame = k;
                    // Just queued: neither ahead nor behind, so the clock is left alone.
                    sQueuedBytes = (unsigned long long) (k * frame + 100) * 4;
                    sLastQueueFrame = k;
                    pv_frame_tick();
                    now = k * frame - start;
                    for (t = now - frame; t <= now + frame; t += 1) {
                        double v = exact(n, t, offs[o]);
                        lo = v < lo ? v : lo;
                        hi = v > hi ? v : hi;
                    }
                    gain = sTestGain[0] / scale;
                    peak = gain > peak ? gain : peak;
                    checks++;
                    if (gain < lo - 40 || gain > hi + 40) {
                        noteWrong++;
                    }
                }
                // The strike: the loudest frame against the N64's loudest moment, less two frames of decay.
                exactPeak = exact(n, n->attack, offs[o]);
                if (offs[o] > n->attack + 3 * frame) {
                    f32 ratio = peak / exactPeak;
                    worstPeak = ratio < worstPeak ? ratio : worstPeak;
                    checks++;
                    if (ratio < 0.92) {
                        noteWrong++;
                    }
                }
            }
        }
        printf("%-30s %5d wrong, quietest strike %3d%% of the N64's\n", n->name, (int) noteWrong,
               (int) (worstPeak * 100 + 0.5));
        wrong += noteWrong;
    }
    printf("voice envelopes: %d checks, %d wrong\n", (int) checks, (int) wrong);
    return wrong != 0;
}
