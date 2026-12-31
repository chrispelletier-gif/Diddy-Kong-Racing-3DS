/*
 * The DSP voice sound engine.
 *
 * The game's sequence players and sound player keep running unchanged on the N64 synthesizer driver (libultra's
 * alAudioFrame): they allocate physical voices and queue parameter changes on them (start, stop, volume, pan, pitch,
 * effect mix) with sample-accurate times. Normally the driver then turns those into a command list for the RSP
 * audio microcode, which the port runs on the CPU (audio_rsp.c). Here the command list is never built: each physical
 * voice is one DSP channel, and its parameter changes become channel settings, applied by the DSP's own frame clock
 * (pv_frame_tick, every 160 output samples) so they keep their timing. The DSP decodes, resamples, envelopes and
 * mixes every voice; the samples are decoded from VADPCM to PCM once at start-up.
 *
 * What differs from the N64: the DSP's resampler and its output rate (about 32.7 kHz instead of 22 kHz, no 22 kHz
 * downsampling of the mix), envelope steps every 4.9 ms instead of every 8 samples, and 24 physical voices instead
 * of 40 (the driver steals the quietest as it did on the N64). The reverbs are the N64's own: both aux buses' delay
 * networks run on the DSP's aux returns (pv_aux_process), at the DSP's rate.
 *
 * The CPU mixer stays as the fallback (Settings > Sound > Sound engine, DKR_AUDIO_DSP=0).
 */
#include <ultra64.h>
#include <string.h>
#include <stdlib.h>
#include "synthInternals.h"
#include "types.h"
#include "port.h"
#include "plat/plat.h"
#include "plat/settings.h"
#include "voices.h"

#define EQPOWER_LENGTH 128
/* The same equal power pan table as env.c. */
static const s16 sEqPower[EQPOWER_LENGTH] = {
    32767, 32764, 32757, 32744, 32727, 32704, 32677, 32644, 32607, 32564, 32517, 32464, 32407, 32344, 32277, 32205,
    32127, 32045, 31958, 31866, 31770, 31668, 31561, 31450, 31334, 31213, 31087, 30957, 30822, 30682, 30537, 30388,
    30234, 30075, 29912, 29744, 29572, 29395, 29214, 29028, 28838, 28643, 28444, 28241, 28033, 27821, 27605, 27385,
    27160, 26931, 26698, 26461, 26220, 25975, 25726, 25473, 25216, 24956, 24691, 24423, 24151, 23875, 23596, 23313,
    23026, 22736, 22442, 22145, 21845, 21541, 21234, 20924, 20610, 20294, 19974, 19651, 19325, 18997, 18665, 18331,
    17993, 17653, 17310, 16965, 16617, 16266, 15913, 15558, 15200, 14840, 14477, 14113, 13746, 13377, 13006, 12633,
    12258, 11881, 11503, 11122, 10740, 10357, 9971,  9584,  9196,  8806,  8415,  8023,  7630,  7235,  6839,  6442,
    6044,  5646,  5246,  4845,  4444,  4042,  3640,  3237,  2833,  2429,  2025,  1620,  1216,  810,   405,   0
};

/******************************** Decoded samples ********************************/

/*
 * A decoded wavetable: the part before the loop (or the whole sample without one), then the loop on its own, as the
 * channels play them. What comes after the loop's end is never heard, so it is not kept.
 */
typedef struct Sample {
    const ALWaveTable *table;
    s16 *head;
    u32 headCount;
    s16 *loop;
    u32 loopCount;
} Sample;

#define SAMPLE_SLOTS 2048 /* a power of two; the banks hold a few hundred wavetables */
static Sample sSamples[SAMPLE_SLOTS];
static u32 sSampleCount;
static u32 sSampleBytes;
static u32 sFiniteLoops;

static s32 sEnabled = -1;
static s32 sPrewarmed, sDecodeFailed; // P88: bank files decoded at start-up, samples that could not be
static s32 sActive;
/* Set once the synth makes its first frame. alInit sets alGlobals before it has built the reverb, and the DSP
 * callback starts before alInit is called. */
static s32 sSynthRunning;
static u32 sSynthRate = 22050;
static PlatSem *sLock;

int pv_enabled(void) {
    if (sEnabled < 0) {
        const char *env = plat_getenv("DKR_AUDIO_DSP");
        sEnabled = (env != NULL) ? (env[0] != '0') : (settings_get("sound_dsp", 1) != 0);
    }
    return sEnabled;
}

int pv_active(void) {
    return sActive;
}

static inline s16 clamp_s16(s32 v) {
    if (v < -0x8000) {
        return -0x8000;
    }
    if (v > 0x7FFF) {
        return 0x7FFF;
    }
    return (s16) v;
}

static Sample *sample_slot(const ALWaveTable *table) {
    u32 i = (((uintptr_t) table) >> 4) & (SAMPLE_SLOTS - 1);
    while (sSamples[i].table != NULL && sSamples[i].table != table) {
        i = (i + 1) & (SAMPLE_SLOTS - 1);
    }
    return &sSamples[i];
}

/* One VADPCM frame (9 bytes) to 16 samples; out[-2] and out[-1] are the previous two samples (audio_rsp.c does the
 * same sums). */
static void adpcm_decode_frame(s16 *out, const u8 *in, const s16 *book) {
    s16 frame[16];
    u32 code = in[0];
    u32 scale = (code & 0xF0) >> 4;
    u32 rshift = (scale < 12) ? 12 - scale : 0;
    const s16 *book1 = book + ((code & 0xF) << 4);
    const s16 *book2 = book1 + 8;
    s32 half, i, k;

    for (i = 0; i < 8; i++) {
        u8 byte = in[1 + i];
        frame[i * 2] = (s16) ((u16) (byte & 0xF0) << 8) >> rshift;
        frame[i * 2 + 1] = (s16) ((u16) (byte & 0x0F) << 12) >> rshift;
    }
    for (half = 0; half < 16; half += 8) {
        const s16 *src = frame + half;
        s16 l1 = out[half - 2];
        s16 l2 = out[half - 1];
        for (i = 0; i < 8; i++) {
            s32 accu = (s32) src[i] << 11;
            accu += book1[i] * l1 + book2[i] * l2;
            for (k = 0; k < i; k++) {
                accu += book2[i - 1 - k] * src[k];
            }
            out[half + i] = clamp_s16(accu >> 11);
        }
    }
}

/* Decodes a wavetable into PCM the channels can play. Returns NULL if it cannot. */
static Sample *sample_decode(ALWaveTable *w) {
    Sample *s = sample_slot(w);
    u32 romOffset = (u32) (uintptr_t) w->base;
    u32 loopStart = 0, loopEnd = 0, loopCount = 0;
    s16 *pcm;
    u32 count, i;

    if (s->table != NULL) {
        return s;
    }
    if (sSampleCount >= SAMPLE_SLOTS / 2) {
        plat_log("voices: too many samples");
        sDecodeFailed++;
        return NULL;
    }
    if (w->type == AL_ADPCM_WAVE) {
        const ALADPCMBook *book = w->waveInfo.adpcmWave.book;
        u32 frames = (u32) w->len / 9;
        const u8 *raw;
        u8 *rawCopy;
        s16 block[2 + 16];
        if (book == NULL || book->order != 2 || book->npredictors < 1 || book->npredictors > 8) {
            plat_log("voices: unsupported ADPCM book (order %d, %d predictors)", book ? (int) book->order : 0,
                     book ? (int) book->npredictors : 0);
            sDecodeFailed++;
            return NULL;
        }
        romOffset &= 0x0FFFFFFF;
        if (romOffset + frames * 9 > port_rom_size()) {
            plat_log("voices: sample outside the ROM");
            sDecodeFailed++;
            return NULL;
        }
        count = frames * 16;
        pcm = pv_backend_alloc(count * 2 + 2);
        if (pcm == NULL) {
            sDecodeFailed++;
            return NULL;
        }
        // P88: straight from the ROM's copy, or (wave data dropped by DKR_ROM_TRIM) a copy read from the SD card.
        port_rom_lock();
        raw = port_rom_ptr(romOffset, frames * 9);
        rawCopy = NULL;
        if (raw == NULL) {
            port_rom_unlock();
            rawCopy = (u8 *) plat_malloc(frames * 9 + 1);
            if (rawCopy == NULL) {
                sDecodeFailed++;
                return NULL;
            }
            port_rom_read(romOffset, rawCopy, frames * 9);
            raw = rawCopy;
        }
        // The decoder's history starts as zeros, then is the previous frame's last two samples.
        block[0] = 0;
        block[1] = 0;
        for (i = 0; i < frames; i++) {
            adpcm_decode_frame(block + 2, raw + i * 9, book->book);
            memcpy(pcm + i * 16, block + 2, 16 * 2);
            block[0] = block[16];
            block[1] = block[17];
        }
        if (rawCopy != NULL) {
            plat_free(rawCopy);
        } else {
            port_rom_unlock();
        }
        if (w->waveInfo.adpcmWave.loop != NULL) {
            loopStart = w->waveInfo.adpcmWave.loop->start;
            loopEnd = w->waveInfo.adpcmWave.loop->end;
            loopCount = w->waveInfo.adpcmWave.loop->count;
        }
    } else if (w->type == AL_RAW16_WAVE) {
        count = (u32) w->len / 2;
        pcm = pv_backend_alloc(count * 2 + 2);
        if (pcm == NULL) {
            sDecodeFailed++;
            return NULL;
        }
        port_rom_read(romOffset, pcm, count * 2);
        port_swap16_array(pcm, count);
        if (w->waveInfo.rawWave.loop != NULL) {
            loopStart = w->waveInfo.rawWave.loop->start;
            loopEnd = w->waveInfo.rawWave.loop->end;
            loopCount = w->waveInfo.rawWave.loop->count;
        }
    } else {
        plat_log("voices: unknown wavetable type %d", w->type);
        sDecodeFailed++;
        return NULL;
    }
    if (loopCount != 0 && loopEnd > loopStart && loopStart < count) {
        if (loopEnd > count) {
            loopEnd = count;
        }
        if (loopCount != 0xFFFFFFFF) {
            sFiniteLoops++; // played as endless, like most players do
        }
        s->head = (loopStart > 0) ? pv_backend_alloc(loopStart * 2) : NULL;
        s->headCount = (s->head != NULL) ? loopStart : 0;
        s->loop = pv_backend_alloc((loopEnd - loopStart) * 2);
        if (s->loop == NULL) {
            pv_backend_free(s->head);
            pv_backend_free(pcm);
            return NULL;
        }
        s->loopCount = loopEnd - loopStart;
        if (s->head != NULL) {
            memcpy(s->head, pcm, loopStart * 2);
            pv_backend_commit(s->head, loopStart * 2);
        }
        memcpy(s->loop, pcm + loopStart, s->loopCount * 2);
        pv_backend_commit(s->loop, s->loopCount * 2);
        pv_backend_free(pcm);
        sSampleBytes += (s->headCount + s->loopCount) * 2;
    } else {
        pv_backend_commit(pcm, count * 2);
        s->head = pcm;
        s->headCount = count;
        s->loop = NULL;
        s->loopCount = 0;
        sSampleBytes += count * 2;
    }
    s->table = w;
    sSampleCount++;
    return s;
}

/* P88: whether both bank files were decoded whole at start-up, so the ROM's wave data is never read again (the ROM
 * trim, os_pi.c, may then drop it). Any sample that failed, or a CPU mixer, says no. */
s32 port_voices_all_decoded(void) {
    return pv_enabled() && sPrewarmed >= 2 && sDecodeFailed == 0;
}

/* Decodes every sample of a bank file when it is loaded (src/audio.c), so no voice waits for its first note. */
void port_voices_prewarm(void *bankFile) {
    ALBankFile *file = bankFile;
    unsigned long long start;
    s32 b, i, j;

    if (!pv_enabled()) {
        return;
    }
    start = plat_time_ns();
    for (b = 0; b < file->bankCount; b++) {
        ALBank *bank = file->bankArray[b];
        if (bank == NULL) {
            continue;
        }
        for (i = -1; i < bank->instCount; i++) {
            ALInstrument *inst = (i < 0) ? bank->percussion : bank->instArray[i];
            if (inst == NULL) {
                continue;
            }
            for (j = 0; j < inst->soundCount; j++) {
                ALSound *sound = inst->soundArray[j];
                if (sound != NULL && sound->wavetable != NULL) {
                    sample_decode(sound->wavetable);
                }
            }
        }
    }
    sPrewarmed++;
    plat_log("voices: %u samples decoded, %u KB, %llu ms (%u with finite loop counts)", (unsigned) sSampleCount,
             (unsigned) (sSampleBytes / 1024), (plat_time_ns() - start) / 1000000ULL, (unsigned) sFiniteLoops);
}

/******************************** Voice updates from the synthesizer ********************************/

enum { EV_START, EV_START_PLAIN, EV_STOP, EV_VOLUME, EV_PAN, EV_FXMIX, EV_PITCH };

typedef struct Event {
    s64 time; /* in synthesizer samples */
    u8 voice, type, pan, fxMix, unity, bus;
    s16 volume;
    s32 samples; /* attack or ramp length */
    f32 pitch;
    const Sample *sample;
} Event;

#define MAX_EVENTS 512
static Event sEvents[MAX_EVENTS];
static s32 sEventCount;
static u32 sEventsDropped;

static PVoice *sPVoices;
static s32 sNumPVoices;

/* Called from alSynNew with the physical voice array; voice i plays on channel i. */
void port_voices_synth_new(PVoice *pvoices, s32 count) {
    sPVoices = pvoices;
    sNumPVoices = count;
    if (count > PV_CHANNELS) {
        sNumPVoices = PV_CHANNELS;
    }
}

/* src/audio.c sizes the synthesizer with this: one physical voice per DSP channel. */
s32 port_voices_max_pvoices(s32 requested) {
    return pv_enabled() ? PV_CHANNELS : requested;
}

/*
 * Makes room in a full event queue (the HOME menu holds the DSP, so nothing is played out while the game's sound thread
 * goes on queueing) by dropping the events that change nothing in the end: any of a voice's events before a later
 * stop of that voice, and a volume, pan, effect mix or pitch change that a later one of the same kind replaces.
 * Dropping the newest instead would lose stops, and leave looping voices sounding after the resume.
 */
static void compact_events(void) {
    static u8 sKeep[MAX_EVENTS];
    s32 lastStop[PV_CHANNELS], i, n;
    u8 seen[PV_CHANNELS];

    for (i = 0; i < PV_CHANNELS; i++) {
        lastStop[i] = -1;
        seen[i] = 0;
    }
    for (i = 0; i < sEventCount; i++) {
        if (sEvents[i].type == EV_STOP && sEvents[i].voice < PV_CHANNELS) {
            lastStop[sEvents[i].voice] = i;
        }
    }
    for (i = sEventCount - 1; i >= 0; i--) {
        const Event *ev = &sEvents[i];
        s32 v = ev->voice;
        sKeep[i] = TRUE;
        if (v >= PV_CHANNELS) {
            continue;
        }
        if (i < lastStop[v]) {
            sKeep[i] = FALSE;
        } else if (ev->type >= EV_VOLUME) {
            u8 bit = 1 << (ev->type - EV_VOLUME);
            sKeep[i] = !(seen[v] & bit);
            seen[v] |= bit;
        }
    }
    for (i = 0, n = 0; i < sEventCount; i++) {
        if (sKeep[i]) {
            sEvents[n++] = sEvents[i];
        }
    }
    sEventCount = n;
}

static void post_event(const Event *ev) {
    if (sEventCount == MAX_EVENTS) {
        compact_events();
    }
    if (sEventCount == MAX_EVENTS) {
        sEventsDropped++;
        return;
    }
    sEvents[sEventCount++] = *ev;
}

/* Translates one queued parameter change of a voice. */
/* A voice's pitch ratio as libultra's resampler plays it: never more than MAX_RATIO, about an octave up. */
static f32 pv_pitch(f32 ratio) {
    return ratio > (f32) MAX_RATIO ? (f32) MAX_RATIO : ratio;
}

static void handle_param(ALSynth *drvr, s32 voice, ALParam *p) {
    PVoice *pv = &sPVoices[voice];
    Event ev;

    // DKR_SYNTH_TRACE=<file>: every voice change, to compare two runs of the music player (lockstep).
    if (p->type == AL_FILTER_START_VOICE_ALT) {
        ALStartParamAlt *a = (ALStartParamAlt *) p;
        plat_trace("DKR_SYNTH_TRACE", "%ld v%d start %p u%d p%.6f vol%d pan%d fx%d n%ld\n", (long) p->delta,
                   (int) voice, (void *) a->wave, (int) a->unity, (double) a->pitch, (int) a->volume, (int) a->pan,
                   (int) a->fxMix, (long) a->samples);
    } else if (p->type == AL_FILTER_SET_PITCH) {
        plat_trace("DKR_SYNTH_TRACE", "%ld v%d pitch %.6f\n", (long) p->delta, (int) voice, (double) p->data.f);
    } else {
        plat_trace("DKR_SYNTH_TRACE", "%ld v%d t%d %ld %ld\n", (long) p->delta, (int) voice, (int) p->type,
                   (long) p->data.i, (long) p->moredata.i);
    }

    bzero(&ev, sizeof(ev));
    ev.time = p->delta;
    ev.voice = (u8) voice;
    ev.bus = pv->unkDC & 1;
    switch (p->type) {
        case AL_FILTER_START_VOICE_ALT: {
            ALStartParamAlt *a = (ALStartParamAlt *) p;
            ev.type = EV_START;
            ev.sample = sample_decode(a->wave);
            ev.unity = a->unity != 0;
            ev.pitch = pv_pitch(a->pitch);
            ev.volume = a->volume;
            ev.pan = a->pan;
            ev.fxMix = (a->fxMix > 127) ? 127 : a->fxMix;
            ev.samples = a->samples;
            break;
        }
        case AL_FILTER_START_VOICE: {
            ALStartParam *a = (ALStartParam *) p;
            ev.type = EV_START_PLAIN;
            ev.sample = sample_decode(a->wave);
            ev.unity = a->unity != 0;
            break;
        }
        case AL_FILTER_STOP_VOICE:
            ev.type = EV_STOP;
            break;
        case AL_FILTER_SET_VOLUME:
            ev.type = EV_VOLUME;
            ev.volume = (s16) p->data.i;
            ev.samples = p->moredata.i;
            break;
        case AL_FILTER_SET_PAN:
            ev.type = EV_PAN;
            ev.pan = (u8) (p->data.i & 127);
            break;
        case AL_FILTER_SET_FXAMT:
            ev.type = EV_FXMIX;
            ev.fxMix = (u8) ((p->data.i < 0 ? -p->data.i : p->data.i) & 127);
            break;
        case AL_FILTER_SET_PITCH:
            ev.type = EV_PITCH;
            ev.pitch = pv_pitch(p->data.f);
            break;
        case AL_FILTER_FREE_VOICE: {
            ALFreeParam *f = (ALFreeParam *) p;
            f->pvoice->offset = 0;
            _freePVoice(drvr, (PVoice *) f->pvoice);
            return;
        }
        default:
            return;
    }
    post_event(&ev);
}

/*
 * Replaces the command list building of alAudioFrame: the parameter changes due within this frame leave the voices'
 * queues for the channels. Returns 0 when the engine is not running and the command list must be built after all.
 */
s32 port_voices_frame(ALSynth *drvr, s32 outLen) {
    s32 frameEnd = drvr->curSamples + outLen;
    s32 i;

    if (!sActive || sPVoices == NULL) {
        return FALSE;
    }
    // The synth's first frame: alInit has finished, so its reverb is whole and the DSP callback may run it.
    __atomic_store_n(&sSynthRunning, TRUE, __ATOMIC_RELEASE);
    plat_sem_wait(sLock);
    for (i = 0; i < sNumPVoices; i++) {
        ALEnvMixer *e = &sPVoices[i].envmixer;
        while (e->ctrlList != NULL && e->ctrlList->delta <= frameEnd) {
            ALParam *p = e->ctrlList;
            handle_param(drvr, i, p);
            e->ctrlList = p->next;
            if (e->ctrlList == NULL) {
                e->ctrlTail = NULL;
            }
            __freeParam(p);
        }
    }
    plat_sem_post(sLock);
    return TRUE;
}

/******************************** The channels, driven by the DSP's frame clock ********************************/

typedef struct Voice {
    s32 playing;
    const Sample *sample;
    s16 volume, pan, dry, wet;
    s32 bus;
    f32 ratio;
    s32 unity;
    f32 curL, curR, tgtL, tgtR; /* envelope gains, in the N64's 0..32767 units */
    f32 rampLeft;               /* synthesizer samples until the target is reached */
    double rampTime;            /* the synthesizer time curL and curR stand at (ramp_catch_up) */
    f32 mix[PV_MIX_COUNT];
} Voice;

static Voice sVoices[PV_CHANNELS];
static s32 sPeakPlaying;
/* DKR_AUDIO_DEBUG=1 logs these now and then: how late events were applied (0 to one DSP frame is on time). */
static s32 sDebug = -1;
static double sLateSum, sLateMax;
static u32 sLateCount;
static u32 sAuxFrames[2];
static s32 sNoFx;

/* The output clock. Playback starts when the game queues its first buffer. */
static s32 sClockStarted;
static u32 sFrame0;
static unsigned long long sQueuedBytes;

static double played_samples(void) {
    if (!sClockStarted) {
        return 0;
    }
    return (double) (pv_backend_frames() - sFrame0) * PV_FRAME_SAMPLES * sSynthRate / PV_OUTPUT_RATE;
}

/*
 * When the game stops queueing audio (it froze, crashed or is paused), the channels would go on looping their
 * samples: with no new output a CPU mixer falls silent, so the voices are muted after this many frames without a
 * buffer (about 0.3 s), and unmuted when the game queues again.
 */
#define PV_STALL_FRAMES 64
static u32 sLastQueueFrame;
static s32 sMuted;
static u32 sUnderruns; // Times the output clock restarted after running past the game's audio (pv_frame_tick)

void pv_output_queue(unsigned numBytes) {
    // Under the lock: the DSP callback reads the 64-bit count and moves sFrame0 (pv_frame_tick), and a 64-bit value
    // can be read half written on the 3DS's 32-bit CPU.
    if (sLock != NULL) {
        plat_sem_wait(sLock);
    }
    if (!sClockStarted) {
        sFrame0 = pv_backend_frames();
        sClockStarted = TRUE;
    }
    sLastQueueFrame = pv_backend_frames();
    sQueuedBytes += numBytes;
    if (sLock != NULL) {
        plat_sem_post(sLock);
    }
}

unsigned pv_output_remaining(void) {
    double played = played_samples() * 4;
    return (played >= (double) sQueuedBytes) ? 0 : (unsigned) ((double) sQueuedBytes - played);
}

static void voice_targets(Voice *v) {
    v->tgtL = (f32) ((v->volume * sEqPower[v->pan]) >> 15);
    v->tgtR = (f32) ((v->volume * sEqPower[EQPOWER_LENGTH - v->pan - 1]) >> 15);
}

static void voice_mix(Voice *v) {
    f32 l = v->curL / 32768.0f;
    f32 r = v->curR / 32768.0f;
    s32 aux = (v->bus == 1) ? PV_MIX_AUX1 : PV_MIX_AUX0;
    bzero(v->mix, sizeof(v->mix));
    v->mix[PV_MIX_FRONT_LEFT] = l * (v->dry / 32768.0f);
    v->mix[PV_MIX_FRONT_RIGHT] = r * (v->dry / 32768.0f);
    v->mix[aux] = l * (v->wet / 32768.0f);
    v->mix[aux + 1] = r * (v->wet / 32768.0f);
}

static void voice_start(Voice *v, s32 ch) {
    voice_mix(v);
    if (v->sample == NULL || v->sample->headCount + v->sample->loopCount == 0) {
        v->playing = FALSE;
        pv_backend_stop(ch);
        return;
    }
    v->playing = TRUE;
    pv_backend_play(ch, v->sample->head, v->sample->headCount, v->sample->loop, v->sample->loopCount,
                    v->ratio * (f32) sSynthRate, v->mix);
}

/*
 * After the console comes back from the HOME menu or sleep, the DSP has been unloaded and reloaded. Whether a channel
 * went on with its sample after that is up to the firmware and libctru's bookkeeping of it; the voices that were
 * playing are restarted from a known point instead: a looping sample from its loop (a held note or an engine goes
 * on sounding), a one-shot sample is dropped (it would have ended anyway). Called by the backend from its frame
 * thread once the DSP is back.
 */
static u32 sResyncs;

void pv_resync(void) {
    s32 i, restarted = 0, dropped = 0;
    for (i = 0; i < PV_CHANNELS; i++) {
        Voice *v = &sVoices[i];
        if (!v->playing || v->sample == NULL) {
            pv_backend_stop(i); // whatever the DSP may have carried over on an idle channel
            continue;
        }
        if (v->sample->loopCount != 0) {
            static const f32 sSilence[PV_MIX_COUNT];
            pv_backend_play(i, NULL, 0, v->sample->loop, v->sample->loopCount, v->ratio * (f32) sSynthRate,
                            sMuted ? sSilence : v->mix);
            restarted++;
        } else {
            v->playing = FALSE;
            pv_backend_stop(i);
            dropped++;
        }
    }
    sResyncs++;
    plat_log("voices: resumed, %d looping voices restarted, %d one-shot voices dropped", (int) restarted,
             (int) dropped);
}

/*
 * DKR_ENV_ATTACK (default 1, 0 = as before): a volume change starts from where the ramp before it had got to at the
 * change's own time. The ramps move once a DSP frame (4.9 ms), so a note's attack and the decay after it often come due
 * in the same frame. Without this the decay replaced an attack that had not moved yet: the note never reached its full
 * volume and rose from silence to its decayed volume instead. Two instruments have a 1 ms attack and then a decay, and
 * lost their strike this way: 105, the chimes of Frosty Village's opening melody, and 115.
 */
static s32 sEnvAttack = -1;

static s32 env_attack_on(void) {
    if (sEnvAttack < 0) {
        sEnvAttack = plat_switch("DKR_ENV_ATTACK", 1) != 0;
    }
    return sEnvAttack;
}

/* Moves a voice's ramp on by this many synthesizer samples. */
static void ramp_step(Voice *v, f32 samples) {
    f32 f = (samples >= v->rampLeft) ? 1.0f : samples / v->rampLeft;
    v->curL += (v->tgtL - v->curL) * f;
    v->curR += (v->tgtR - v->curR) * f;
    v->rampLeft -= samples;
    if (v->rampLeft <= 0) {
        v->rampLeft = 0;
        v->curL = v->tgtL;
        v->curR = v->tgtR;
    }
}

/* Before a volume change due at this time: the part of the ramp under way that the frame ticks have not played yet. */
static void ramp_catch_up(Voice *v, double time) {
    if (v->rampLeft > 0 && time > v->rampTime && env_attack_on()) {
        ramp_step(v, (f32) (time - v->rampTime));
    }
    v->rampTime = time;
}

static void apply_event(const Event *ev) {
    Voice *v = &sVoices[ev->voice];
    s32 ch = ev->voice;

    switch (ev->type) {
        case EV_START:
            v->sample = ev->sample;
            v->bus = ev->bus;
            v->volume = ev->volume;
            v->pan = ev->pan;
            v->dry = sEqPower[ev->fxMix];
            v->wet = sEqPower[EQPOWER_LENGTH - ev->fxMix - 1];
            v->unity = ev->unity;
            v->ratio = ev->unity ? 1.0f : ev->pitch;
            voice_targets(v);
            if (ev->samples > 0) {
                v->curL = 1.0f;
                v->curR = 1.0f;
                v->rampLeft = (f32) ev->samples;
                v->rampTime = (double) ev->time;
            } else {
                v->curL = v->tgtL;
                v->curR = v->tgtR;
                v->rampLeft = 0;
            }
            voice_start(v, ch);
            break;
        case EV_START_PLAIN:
            v->sample = ev->sample;
            v->bus = ev->bus;
            v->unity = ev->unity;
            if (ev->unity) {
                v->ratio = 1.0f;
            }
            voice_start(v, ch);
            break;
        case EV_STOP:
            v->playing = FALSE;
            // The N64 filter resets to a volume of 1: a plain restart is silent until the next volume change.
            v->volume = 1;
            voice_targets(v);
            v->curL = v->tgtL;
            v->curR = v->tgtR;
            v->rampLeft = 0;
            pv_backend_stop(ch);
            break;
        case EV_VOLUME:
            ramp_catch_up(v, (double) ev->time);
            v->volume = ev->volume;
            voice_targets(v);
            v->rampLeft = (f32) ev->samples;
            if (ev->samples <= 0) {
                v->curL = v->tgtL;
                v->curR = v->tgtR;
            }
            break;
        case EV_PAN:
            v->pan = ev->pan;
            voice_targets(v);
            if (v->rampLeft <= 0) {
                v->curL = v->tgtL;
                v->curR = v->tgtR;
            }
            break;
        case EV_FXMIX:
            v->dry = sEqPower[ev->fxMix];
            v->wet = sEqPower[EQPOWER_LENGTH - ev->fxMix - 1];
            break;
        case EV_PITCH:
            if (!v->unity) {
                v->ratio = ev->pitch;
                if (v->playing) {
                    pv_backend_set_rate(ch, v->ratio * (f32) sSynthRate);
                }
            }
            break;
    }
}

void pv_frame_tick(void) {
    f32 step = (f32) PV_FRAME_SAMPLES * sSynthRate / PV_OUTPUT_RATE;
    double now;
    s32 i, k, n, playing = 0;

    if (!sActive) {
        return;
    }
    // Not waited for: this is the DSP's thread, which must not stall on the sound thread (it holds the lock for a
    // whole synth frame). The events wait for the next tick instead, 5 ms on.
    if (!plat_sem_try_wait(sLock)) {
        goto events_done;
    }
    now = played_samples();
    if (sClockStarted && (double) (sQueuedBytes / 4) - now > (double) sSynthRate / 4) {
        /*
         * The game is more than 0.25 s ahead of the output. The game's sound thread goes on synthesizing while the
         * HOME menu holds the DSP (its audio tasks need no RSP, so the paused renderer does not hold it), and its
         * frames are sized to a minimum of nearly real time, so it never drains the lead again: every later sound
         * would play that much late, and the event ring would overflow. The output skips to the game's time.
         */
        double behind = (double) (sQueuedBytes / 4) - now;
        sFrame0 = pv_backend_frames() - (u32) ((double) (sQueuedBytes / 4) * PV_OUTPUT_RATE /
                                               ((double) sSynthRate * PV_FRAME_SAMPLES));
        now = played_samples();
        plat_log("voices: the output was %.0f ms behind the game (the DSP was held): skipped ahead, %d events pending",
                 behind * 1000.0 / sSynthRate, (int) sEventCount);
    } else if (sClockStarted && now - (double) (sQueuedBytes / 4) > (double) sSynthRate / 30) {
        /*
         * The other way: the output ran on past what the game queued (its sound thread stalled: a load, a busy
         * core). Kept as a debt, the game would size its next frames at about twice real time to pay it back, and
         * music and sound timers would run fast for as long as the stall lasted. As on the N64 (and the CPU mixer),
         * the gap is just lost: the clock restarts from what was queued.
         */
        sFrame0 = pv_backend_frames() - (u32) ((double) (sQueuedBytes / 4) * PV_OUTPUT_RATE /
                                               ((double) sSynthRate * PV_FRAME_SAMPLES));
        now = played_samples();
        sUnderruns++;
    }
    // Events whose time has come, in the order they were queued; later ones wait (they stay in order).
    n = 0;
    for (i = 0; i < sEventCount; i++) {
        if ((double) sEvents[i].time <= now) {
            double late = now - (double) sEvents[i].time;
            sLateSum += late;
            sLateCount++;
            if (late > sLateMax) {
                sLateMax = late;
            }
            apply_event(&sEvents[i]);
        } else {
            sEvents[n++] = sEvents[i];
        }
    }
    sEventCount = n;
    plat_sem_post(sLock);
events_done:

    if (sClockStarted) {
        s32 stalled = (pv_backend_frames() - sLastQueueFrame) > PV_STALL_FRAMES;
        if (stalled != sMuted) {
            static const f32 sSilence[PV_MIX_COUNT];
            sMuted = stalled;
            for (i = 0; i < PV_CHANNELS; i++) {
                if (sVoices[i].playing) {
                    pv_backend_set_mix(i, stalled ? sSilence : sVoices[i].mix);
                }
            }
            if (sDebug > 0) {
                plat_log("voices: %s, the game %s queueing audio", stalled ? "muted" : "unmuted",
                         stalled ? "stopped" : "resumed");
            }
        }
    }

    for (i = 0; i < PV_CHANNELS; i++) {
        Voice *v = &sVoices[i];
        f32 mixBefore[PV_MIX_COUNT];
        if (!v->playing) {
            continue;
        }
        playing++;
        memcpy(mixBefore, v->mix, sizeof(mixBefore));
        if (v->rampLeft > 0) {
            ramp_step(v, step);
            v->rampTime += step;
        }
        voice_mix(v);
        for (k = 0; k < PV_MIX_COUNT && !sMuted; k++) {
            if (mixBefore[k] != v->mix[k]) {
                pv_backend_set_mix(i, v->mix);
                break;
            }
        }
    }
    if (playing > sPeakPlaying) {
        sPeakPlaying = playing;
    }
    if (sDebug < 0) {
        const char *env = plat_getenv("DKR_AUDIO_DEBUG");
        sDebug = (env != NULL && env[0] == '1');
    }
    if (sDebug && (pv_backend_frames() % 1024) == 0 && sLateCount != 0) {
        plat_log("voices: %d playing (peak %d), %u events late by %.0f avg %.0f max samples, %u dropped, "
                 "%u pending, aux frames %u/%u",
                 (int) playing, (int) sPeakPlaying, (unsigned) sLateCount, sLateSum / sLateCount, sLateMax,
                 (unsigned) sEventsDropped, (unsigned) sEventCount, (unsigned) sAuxFrames[0],
                 (unsigned) sAuxFrames[1]);
    }
}

const char *pv_describe(void) {
    static char sText[32];
    sprintf(sText, "dsp/%dv", (int) sPeakPlaying);
    return sText;
}

/* For bug reports: the engine's state and counters in one line. */
const char *pv_status(void) {
    static char sText[160];
    s32 i, playing = 0;
    for (i = 0; i < PV_CHANNELS; i++) {
        playing += sVoices[i].playing ? 1 : 0;
    }
    sprintf(sText, "%d playing (peak %d), %u events late by %.0f avg %.0f max samples, %u dropped, %u pending, "
                   "%s, %u resumes, %u underruns, aux frames %u/%u",
            (int) playing, (int) sPeakPlaying, (unsigned) sLateCount, sLateCount ? sLateSum / sLateCount : 0.0,
            sLateMax, (unsigned) sEventsDropped, (unsigned) sEventCount, sMuted ? "muted" : "unmuted",
            (unsigned) sResyncs, (unsigned) sUnderruns, (unsigned) sAuxFrames[0], (unsigned) sAuxFrames[1]);
    return sText;
}

/******************************** The N64 reverb on the aux returns ********************************/

#include "fx_ref.inc"
#include "fx_fast.inc"

/* Delay lengths in drvrnew.c are in samples at the game's rate; here the reverb runs at the DSP's. */
f32 port_fx_rate_scale(void) {
    return pv_enabled() ? (f32) sSynthRate / PV_OUTPUT_RATE : gPortAudioRateScale;
}

/* Which reverb arithmetic pv_aux_process runs: fx_process_fast (DKR_FX_FAST, U2) or fx_process. Set by pv_aux_frame. */
static s32 sFxFastNow;

void pv_aux_process(int bus, int *left, int *right, int count) {
    ALSynth *drvr;
    s32 done = 0;

    if (!sActive || !__atomic_load_n(&sSynthRunning, __ATOMIC_ACQUIRE) || alGlobals == NULL || bus < 0 || bus > 1) {
        return;
    }
    drvr = &alGlobals->drvr;
    // A switch (not env.txt only), so a bench row can turn the reverb off for its own race (Confirm bench, P70).
    sNoFx = plat_switch("DKR_AUDIO_NOFX", 0) == 1;
    for (done = 0; done < count; done++) {
        if (left[done] != 0 || right[done] != 0) {
            sAuxFrames[bus]++;
            break;
        }
    }
    if (sNoFx) {
        // For comparison: no reverb at all.
        bzero(left, count * sizeof(int));
        bzero(right, count * sizeof(int));
        return;
    }
    done = 0;
    while (done < count) {
        s32 n = (count - done > FX_MAX) ? FX_MAX : count - done;
        if (sFxFastNow) {
            fx_process_fast(&drvr->auxBus[bus].fx[0], left + done, right + done, n, port_fx_rate_scale());
        } else {
            fx_process(&drvr->auxBus[bus].fx[0], left + done, right + done, n, port_fx_rate_scale());
        }
        done += n;
    }
}

/*
 * P70 A1 (DKR_AUX_FAST, proposals/3ds-old3ds-untried-gains-p70.md): the reverb on a cached copy of the bus. On the
 * 3DS the buses live in the DSP's shared memory, and pv_aux_process worked on it in place, sample by sample (two
 * reads and a write a sample for the input, the returns, the zero scan): the callback cost ~0.8 ms each on an Old
 * 3DS (the results' sndcb column, 5.3-5.5 ms of the game core a 30 fps frame), several times the arithmetic. Here one
 * block copy in to a cached buffer, the same pv_aux_process on it, one block copy out to where the DSP reads the
 * returns. Same arithmetic in the same order: bit-identical, which DKR_AUX_FAST_CHECK proves on the console.
 */
static int sAuxBuf[2 * PV_FRAME_SAMPLES] __attribute__((aligned(32)));

static void aux_run_fast(int bus, const int *in, int *out, int count) {
    memcpy(sAuxBuf, in, 2 * count * sizeof(int));
    pv_aux_process(bus, sAuxBuf, sAuxBuf + count, count);
    memcpy(out, sAuxBuf, 2 * count * sizeof(int));
}

/* The old way: in place on the bus (the DSP's memory on the 3DS), then the returns to where the DSP reads them. */
static void aux_run_old(int bus, int *in, int *out, int count) {
    pv_aux_process(bus, in, in + count, count);
    if (out != in) {
        memcpy(out, in, 2 * count * sizeof(int));
    }
}

/*
 * DKR_AUX_FAST_CHECK: every 64th frame of a bus, the old way and the fast way from the same reverb state on the same
 * sends; the returns and the state after (delay line, write position, each section's chorus, resampler and low pass
 * state) must be identical. Counted in the race's checks (CSV "chk", "aux fast"), logged every 256 checks. Rule K6:
 * DKR_AUX_FAST_CHECK=2 leaves out the state restore before the fast run (so it starts one frame on), which must be
 * reported as wrong on every check.
 */
#define AUX_SNAP_SECTIONS 16
typedef struct {
    s16 *ring;
    u32 cap;
    s16 *input;
    f32 rsval[AUX_SNAP_SECTIONS], rsfrac[AUX_SNAP_SECTIONS];
    s32 rsdelta[AUX_SNAP_SECTIONS], lpFirst[AUX_SNAP_SECTIONS];
    s16 lpState[AUX_SNAP_SECTIONS];
    u32 auxFrames;
} AuxSnap;

static AuxSnap sAuxSnap[3];
static u32 sAuxCheckFrames[2], sAuxChecks, sAuxChecksWrong, sAuxSamplesWrong;

/* Whether the bus's reverb state can be saved (a ring of at most a known number of sections). */
static ALFx *aux_fx(int bus) {
    ALFx *r;
    if (!sActive || !__atomic_load_n(&sSynthRunning, __ATOMIC_ACQUIRE) || alGlobals == NULL) {
        return NULL;
    }
    r = &alGlobals->drvr.auxBus[bus].fx[0];
    return (r->section_count <= AUX_SNAP_SECTIONS) ? r : NULL;
}

static s32 aux_snap_save(ALFx *r, int bus, AuxSnap *s) {
    s32 i;
    if (s->cap < r->length) {
        s16 *ring = realloc(s->ring, r->length * sizeof(s16));
        if (ring == NULL) {
            return FALSE;
        }
        s->ring = ring;
        s->cap = r->length;
    }
    if (r->length != 0 && r->base != NULL) {
        memcpy(s->ring, r->base, r->length * sizeof(s16));
    }
    s->input = r->input;
    for (i = 0; i < r->section_count; i++) {
        ALDelay *d = &r->delay[i];
        s->rsval[i] = d->rsval;
        s->rsdelta[i] = d->rsdelta;
        s->rsfrac[i] = d->rs != NULL ? d->rs->delta : 0;
        s->lpState[i] = d->lp != NULL ? ((s16 *) d->lp->fstate)[3] : 0;
        s->lpFirst[i] = d->lp != NULL ? d->lp->first : 0;
    }
    s->auxFrames = sAuxFrames[bus];
    return TRUE;
}

static void aux_snap_restore(ALFx *r, int bus, const AuxSnap *s) {
    s32 i;
    if (r->length != 0 && r->base != NULL) {
        memcpy(r->base, s->ring, r->length * sizeof(s16));
    }
    r->input = s->input;
    for (i = 0; i < r->section_count; i++) {
        ALDelay *d = &r->delay[i];
        d->rsval = s->rsval[i];
        d->rsdelta = s->rsdelta[i];
        if (d->rs != NULL) {
            d->rs->delta = s->rsfrac[i];
        }
        if (d->lp != NULL) {
            ((s16 *) d->lp->fstate)[3] = s->lpState[i];
            d->lp->first = s->lpFirst[i];
        }
    }
    sAuxFrames[bus] = s->auxFrames;
}

/* How many of the state's values differ (the ring's samples one each). Floats compared by their bits. */
static u32 aux_snap_differ(const ALFx *r, const AuxSnap *a, const AuxSnap *b) {
    u32 n = 0;
    s32 i;
    for (i = 0; i < (s32) r->length; i++) {
        n += a->ring[i] != b->ring[i];
    }
    n += a->input != b->input;
    n += __builtin_memcmp(a->rsval, b->rsval, r->section_count * sizeof(f32)) != 0;
    n += __builtin_memcmp(a->rsfrac, b->rsfrac, r->section_count * sizeof(f32)) != 0;
    n += __builtin_memcmp(a->rsdelta, b->rsdelta, r->section_count * sizeof(s32)) != 0;
    n += __builtin_memcmp(a->lpState, b->lpState, r->section_count * sizeof(s16)) != 0;
    n += __builtin_memcmp(a->lpFirst, b->lpFirst, r->section_count * sizeof(s32)) != 0;
    return n;
}

static void aux_check(ALFx *r, int bus, int *in, int *out, int count, s32 broken) {
    static int sOrig[2 * PV_FRAME_SAMPLES], sRef[2 * PV_FRAME_SAMPLES];
    u32 wrong = 0;
    s32 i;

    if (!aux_snap_save(r, bus, &sAuxSnap[0])) {
        aux_run_fast(bus, in, out, count);
        return;
    }
    memcpy(sOrig, in, 2 * count * sizeof(int));
    aux_run_old(bus, in, out, count);
    memcpy(sRef, out, 2 * count * sizeof(int));
    aux_snap_save(r, bus, &sAuxSnap[1]);
    if (!broken) {
        aux_snap_restore(r, bus, &sAuxSnap[0]);
    }
    memcpy(in, sOrig, 2 * count * sizeof(int));
    aux_run_fast(bus, in, out, count);
    aux_snap_save(r, bus, &sAuxSnap[2]);
    for (i = 0; i < 2 * count; i++) {
        wrong += out[i] != sRef[i];
    }
    sAuxSamplesWrong += wrong;
    wrong += aux_snap_differ(r, &sAuxSnap[1], &sAuxSnap[2]);
    sAuxChecks++;
    sAuxChecksWrong += wrong != 0;
    plat_check_report("aux fast", wrong != 0);
    if ((sAuxChecks % 256) == 1) {
        plat_log("aux fast check%s: %u checks, %u wrong (%u return samples differ)",
                 broken ? " (broken on purpose: state restore left out)" : "", (unsigned) sAuxChecks,
                 (unsigned) sAuxChecksWrong, (unsigned) sAuxSamplesWrong);
    }
}

/* The bus the usual way: on the cached copy or in place (DKR_AUX_FAST), with the reverb arithmetic sFxFastNow says. */
static void aux_run(int bus, int *in, int *out, int count) {
    // Old 3DS default 1 (Confirm bench run 77: sound callback -0.3 ms a frame in 6 of 6 races, check 0 wrong; the
    // same arithmetic, bit-identical). DKR_AUX_FAST=0 brings back the old way; the New 3DS keeps it.
    if (plat_switch("DKR_AUX_FAST", plat_old_3ds() ? 1 : 0) == 1) {
        aux_run_fast(bus, in, out, count);
    } else {
        aux_run_old(bus, in, out, count);
    }
}

/*
 * DKR_FX_FAST_CHECK (U2): every 64th frame of a bus, the reverb with fx_process and with fx_process_fast from the same
 * state on the same sends; the returns and the state after (aux_snap_differ: delay line, write position, each
 * section's chorus, resampler and low pass state) must be identical. Counted in the race's checks (CSV "chk",
 * "fx fast"), logged every 256 checks. Rule K6: DKR_FX_FAST_CHECK=2 leaves out the fast run's first feed back write
 * to the delay line (sFxFastBreak), which must be reported as wrong whenever the reverb has sound in it.
 */
static u32 sFxCheckFrames[2], sFxChecks, sFxChecksWrong, sFxSamplesWrong;

static void fx_check(ALFx *r, int bus, int *in, int *out, int count, s32 broken) {
    static int sOrig[2 * PV_FRAME_SAMPLES], sRef[2 * PV_FRAME_SAMPLES];
    u32 wrong = 0;
    s32 i;

    if (!aux_snap_save(r, bus, &sAuxSnap[0])) {
        aux_run(bus, in, out, count);
        return;
    }
    memcpy(sOrig, in, 2 * count * sizeof(int));
    sFxFastNow = FALSE;
    aux_run(bus, in, out, count);
    memcpy(sRef, out, 2 * count * sizeof(int));
    aux_snap_save(r, bus, &sAuxSnap[1]);
    aux_snap_restore(r, bus, &sAuxSnap[0]);
    memcpy(in, sOrig, 2 * count * sizeof(int));
    sFxFastNow = TRUE;
    sFxFastBreak = broken;
    aux_run(bus, in, out, count);
    sFxFastBreak = FALSE;
    aux_snap_save(r, bus, &sAuxSnap[2]);
    for (i = 0; i < 2 * count; i++) {
        wrong += out[i] != sRef[i];
    }
    sFxSamplesWrong += wrong;
    wrong += aux_snap_differ(r, &sAuxSnap[1], &sAuxSnap[2]);
    sFxChecks++;
    sFxChecksWrong += wrong != 0;
    plat_check_report("fx fast", wrong != 0);
    if ((sFxChecks % 256) == 1) {
        plat_log("fx fast check%s: %u checks, %u wrong (%u return samples differ)",
                 broken ? " (broken on purpose: first feed back write left out)" : "", (unsigned) sFxChecks,
                 (unsigned) sFxChecksWrong, (unsigned) sFxSamplesWrong);
    }
}

void pv_aux_frame(int bus, int *in, int *out, int count) {
    s32 check;
    ALFx *r;
    // U2: the reverb arithmetic rewritten, same results (DKR_FX_FAST_CHECK proves it on the console). The Old 3DS
    // default since Bench 21 (run 83, issue #664, 7ce7ebd): sound callback -1.9 ms a frame on core 0, -2.4 on core 1,
    // self-check 203 compares 0 differ, its K6 break 180 WRONG.
    sFxFastNow = plat_switch("DKR_FX_FAST", plat_old_3ds() ? 1 : 0) == 1;
    if (bus < 0 || bus > 1 || count > PV_FRAME_SAMPLES) {
        aux_run_old(bus, in, out, count);
        return;
    }
    check = plat_switch("DKR_FX_FAST_CHECK", 0);
    if (check != 0 && (sFxCheckFrames[bus]++ % 64) == 0 && (r = aux_fx(bus)) != NULL) {
        fx_check(r, bus, in, out, count, check == 2);
        return;
    }
    check = plat_switch("DKR_AUX_FAST_CHECK", 0);
    if (check != 0 && (sAuxCheckFrames[bus]++ % 64) == 0 && (r = aux_fx(bus)) != NULL) {
        aux_check(r, bus, in, out, count, check == 2);
        return;
    }
    aux_run(bus, in, out, count);
}

/******************************** Start-up ********************************/

/* From the platform's audio output start (osAiSetFrequency): the backend's channels, if the player wants them. */
void port_voices_start(u32 synthRate) {
    if (!pv_enabled()) {
        return;
    }
    sSynthRate = synthRate;
    if (sLock == NULL) {
        sLock = plat_sem_create(1);
    }
    if (!pv_backend_init(synthRate)) {
        plat_log("voices: no DSP channels, using the CPU mixer");
        return;
    }
    sActive = TRUE;
    plat_log("voices: DSP voices at %u Hz, %u samples decoded (%u KB)", (unsigned) synthRate,
             (unsigned) sSampleCount, (unsigned) (sSampleBytes / 1024));
}
