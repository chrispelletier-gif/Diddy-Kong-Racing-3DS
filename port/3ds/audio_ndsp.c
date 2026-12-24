/*
 * Audio output through the DSP (ndsp). Each buffer handed to the emulated AI becomes one ndsp wave buffer.
 * If the DSP is unavailable (no dspfirm.cdc), output is discarded but timed as if it were played, so the
 * game's audio pacing still works.
 *
 * Also the Settings menu's Sound page: which core mixes, the mixer rate, the DSP's resampling filter and a larger
 * output buffer.
 */
#include <3ds.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "plat/options.h"
#include "plat/plat.h"
#include "plat/profile.h"
#include "plat/settings.h"
#include "audio/voices.h"
#include "audio/sound_core.h"
#include "audio/sound_home.h"

u32 port_audio_output_remaining_bytes(void);
static u32 queued_bytes(void);
int plat_3ds_audio_on_system_core(void);
void port_voices_start(u32 synthRate);
static void voices_apply_interp(void);

#define NUM_WAVEBUFS 8
#define WAVEBUF_BYTES 8192

static ndspWaveBuf sWaveBufs[NUM_WAVEBUFS];
static u8 *sSampleData;
static u32 sWaveBufBytes[NUM_WAVEBUFS];
static int sNextBuf;
static volatile int sDspAvailable;
static u32 sFrequency = 22050;
static FILE *sVoiceDump; /* DKR_DUMP_AUDIO with the DSP voices */

/* Live settings: the DSP's polyphase filter instead of linear interpolation, and extra queued sound. */
static volatile int sSmooth = -1;
static volatile int sLargeBuffer = -1;

static void load_settings(void) {
    if (sSmooth < 0) {
        sSmooth = settings_get("sound_smooth", 1) != 0;
        sLargeBuffer = settings_get("sound_buffer", 0) != 0;
    }
}

/* The mixer rate setting: 0 the game's own (22050 Hz), 1 32000 Hz. DKR_AUDIO_RATE overrides it. With the DSP voices
 * the game's synthesizer keeps its own rate (the DSP resamples every voice to its output rate anyway). */
u32 port_audio_output_rate(u32 requested) {
    const char *env = plat_getenv("DKR_AUDIO_RATE");
    if (pv_enabled()) {
        return requested;
    }
    if (env != NULL && atoi(env) > 0) {
        return (u32) atoi(env);
    }
    return settings_get("sound_rate", 0) ? 32000 : requested;
}

static void apply_interp(void) {
    ndspChnSetInterp(0, sSmooth ? NDSP_INTERP_POLYPHASE : NDSP_INTERP_LINEAR);
    voices_apply_interp();
}

/* Fallback clock used when the DSP is unavailable. */
static unsigned long long sFakeStart;
static unsigned long long sFakeQueued;

/* Tells the player on the bottom screen why there is no sound, spotting a misnamed firmware file if there is one. */
static void explain_missing_dsp_firmware(void) {
    DIR *dir;
    struct dirent *entry;
    char misnamed[256] = "";

    dir = opendir("sdmc:/3ds");
    if (dir != NULL) {
        while ((entry = readdir(dir)) != NULL) {
            if (strncasecmp(entry->d_name, "dspfirm", 7) == 0 && strcmp(entry->d_name, "dspfirm.cdc") != 0) {
                snprintf(misnamed, sizeof(misnamed), "%s", entry->d_name);
                break;
            }
        }
        closedir(dir);
    }
    plat_status("No sound: DSP firmware not found.");
    if (misnamed[0] != '\0') {
        plat_status("Found sdmc:/3ds/%s: rename it to exactly dspfirm.cdc (Windows may be hiding an extension)",
                    misnamed);
    } else {
        plat_status("Put dspfirm.cdc in sdmc:/3ds/");
    }
}

/* DKR_HOME_SAFE (plat_3ds.c): the sound's own steps to the HOME menu or sleep and back, in the step trace. */
static dspHookCookie sDspTraceCookie, sDspAfterCookie;

/* DKR_HOME_SOUND (audio/sound_home.h): a callback in flight on the ndsp thread, and the holds that keep the next one
 * off the helper on core 1 (bit 1: the system core's share is going away, plat_3ds.c; bit 2: the DSP goes to sleep). */
static volatile int sCbInFlight, sCbHold;
static void sleep_1ms(void) {
    svcSleepThread(1000000);
}
static int home_sound_on(void) {
    return plat_switch("DKR_HOME_SOUND", 1) != 0;
}

/* plat.h: sets the hold bit and waits until no callback is in flight (ms waited, -1 if one still was after maxMs). */
int plat_audio_home_settle(int bit, int maxMs) {
    __sync_fetch_and_or(&sCbHold, bit);
    return sound_home_settle(&sCbInFlight, maxMs, sleep_1ms);
}
void plat_audio_home_release(int bit) {
    __sync_fetch_and_and(&sCbHold, ~bit);
}

/*
 * DKR_HOME_SOUND, as 0.3 (Lead 2026-12-18): from the start of the way to the HOME menu or sleep until the DSP has woken
 * again, every callback runs inline on the ndsp thread, with no hand-over to the helper at all (hold bit 4). The bit is
 * set before the renderer is asked to stop and the share drops; it goes when both the game is back
 * (plat_3ds_pause_renderer(0)) and the DSP is awake (dsp_after_hook), whichever comes last.
 */
static volatile int sCbHelper; // (Defined with the helper below: 0 not started, 1 running, -1 couldn't be created)
static volatile int sDspAsleep, sAwayBack = 1;
static void home_inline_end(int traced) {
    if ((sCbHold & 4) == 0) {
        return;
    }
    plat_audio_home_release(4);
    if (traced) {
        plat_3ds_home_trace("sound back on core 1");
    } else {
        plat_log("home menu: sound back on core 1 (after the DSP woke)");
    }
}
void plat_audio_home_inline(int on) {
    if (!home_sound_on() || sCbHelper <= 0) {
        return; // (No helper: every callback runs inline already)
    }
    if (on) {
        char line[96];
        int busy = sCbInFlight, ms;
        sAwayBack = 0;
        ms = plat_audio_home_settle(4, 100);
        snprintf(line, sizeof(line), "sound inline for HOME (%s, %d ms)", busy ? "a callback was in flight" : "none in flight",
                 ms);
        plat_3ds_home_trace(line);
    } else {
        sAwayBack = 1;
        if (!sDspAsleep) {
            home_inline_end(1);
        }
    }
}

static void dsp_trace_hook(DSP_HookType hook) {
    if (hook == DSPHOOK_ONSLEEP && home_sound_on()) {
        // Runs before ndsp's own hook: ndsp's sleep needs the ndsp thread to keep handing the DSP frames, so no
        // callback may be waiting for the helper on core 1 then (audio/sound_home.h).
        char line[128];
        int busy = sCbInFlight;
        int ms = plat_audio_home_settle(2, 100);
        snprintf(line, sizeof(line), "sound callback %s (%s, %d ms); the DSP goes to sleep next (libctru's ndsp)",
                 ms >= 0 ? "settled" : "STILL WAITING", busy ? "one was in flight" : "none in flight", ms);
        plat_3ds_home_trace(line);
        return;
    }
    if (hook != DSPHOOK_ONSLEEP) {
        plat_3ds_home_trace_back(); // The DSP's wake (or cancelled sleep) is the first step of the way back
    }
    plat_3ds_home_trace(hook == DSPHOOK_ONSLEEP    ? "screens handed over; the DSP goes to sleep next (libctru's ndsp)"
                        : hook == DSPHOOK_ONWAKEUP ? "the DSP wakes next (libctru's ndsp)"
                                                   : "the DSP's sleep cancelled");
}

/* DKR_HOME_SOUND: hooked before ndspInit, so libctru calls it after ndsp's own hook (newest first). */
static void dsp_after_hook(DSP_HookType hook) {
    if (!home_sound_on()) {
        return;
    }
    if (hook == DSPHOOK_ONSLEEP) {
        sDspAsleep = 1;
        plat_3ds_home_trace("the DSP is asleep (libctru's ndsp sleep returned); libctru releases the GPU and jumps to "
                            "the HOME menu next (the next line is the way back)");
    } else {
        sDspAsleep = 0;
        plat_3ds_home_trace_back();
        plat_audio_home_release(2);
        if (sAwayBack) {
            home_inline_end(0); // The game came back first: the helper again now
        }
        plat_3ds_home_trace(hook == DSPHOOK_ONWAKEUP ? "the DSP is awake (libctru's ndsp)"
                                                     : "the DSP's sleep cancelled (libctru's ndsp)");
    }
}

void port_audio_output_init(u32 frequency) {
    float mix[12];
    int i;

    sFrequency = frequency;
    load_settings();
    dspHook(&sDspAfterCookie, dsp_after_hook); // DKR_HOME_SOUND: before ndspInit, so it runs after ndsp's hook
    if (ndspInit() != 0) {
        plat_log("ndspInit failed, audio disabled");
        explain_missing_dsp_firmware();
        return;
    }
    sSampleData = linearAlloc(NUM_WAVEBUFS * WAVEBUF_BYTES);
    if (sSampleData == NULL) {
        ndspExit();
        return;
    }
    // DKR_HOME_SAFE: hooked after ndspInit, so libctru calls it before ndsp's own hook (newest first)
    dspHook(&sDspTraceCookie, dsp_trace_hook);
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(0);
    apply_interp();
    ndspChnSetRate(0, (float) frequency);
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    memset(mix, 0, sizeof(mix));
    mix[0] = 1.0f;
    mix[1] = 1.0f;
    ndspChnSetMix(0, mix);
    memset(sWaveBufs, 0, sizeof(sWaveBufs));
    for (i = 0; i < NUM_WAVEBUFS; i++) {
        sWaveBufs[i].data_vaddr = sSampleData + i * WAVEBUF_BYTES;
        sWaveBufs[i].status = NDSP_WBUF_DONE;
    }
    sDspAvailable = 1;
    port_voices_start(frequency);
    plat_status(pv_active() ? "Sound started (DSP voices)" : "Sound started");
}

/* The application is closing. Later calls see no DSP and only count time. */
static aptHookCookie sVoiceAptCookie;

void port_audio_output_exit(void) {
    if (sDspAvailable) {
        int i;
        sDspAvailable = 0;
        ndspSetCallback(NULL, NULL);
        aptUnhook(&sVoiceAptCookie);
        for (i = 0; i < PV_CHANNELS; i++) {
            ndspChnWaveBufClear(i);
        }
        ndspExit();
        if (sVoiceDump != NULL) {
            fclose(sVoiceDump);
            sVoiceDump = NULL;
        }
    }
}

/*
 * From the crash handler (bugreport_3ds.c): the DSP would go on playing the channels' looping samples after the
 * program ends, so its program is unloaded. Only a service call, no locks: the handler cannot take any.
 */
void plat_audio_crash_silence(void) {
    if (sDspAvailable) {
        DSP_UnloadComponent();
    }
}

static unsigned long long fake_played_bytes(void) {
    if (sFakeStart == 0) {
        return 0;
    }
    return (plat_time_ns() - sFakeStart) * sFrequency / 1000000000ULL * 4;
}

void port_audio_output_queue(const s16 *samples, u32 numBytes) {
    ndspWaveBuf *wb;

    if (pv_active()) {
        // The DSP voices play the sound; this buffer only keeps the game's audio clock.
        pv_output_queue(numBytes);
        return;
    }
    if (!sDspAvailable) {
        if (sFakeStart == 0 || fake_played_bytes() > sFakeQueued) {
            sFakeStart = plat_time_ns();
            sFakeQueued = 0;
        }
        sFakeQueued += numBytes;
        return;
    }

    wb = &sWaveBufs[sNextBuf];
    if (wb->status == NDSP_WBUF_QUEUED || wb->status == NDSP_WBUF_PLAYING) {
        // Every buffer is still in flight: the game is producing faster than the DSP plays. Drop this one.
        gPlatCounters[PLAT_COUNTER_AUDIO_DROPPED]++;
        return;
    }
    if (ndspChnIsPlaying(0) == false || queued_bytes() == 0) {
        gPlatCounters[PLAT_COUNTER_AUDIO_UNDERRUN]++;
    }
    if (numBytes > WAVEBUF_BYTES) {
        numBytes = WAVEBUF_BYTES;
    }
    memcpy((void *) wb->data_vaddr, samples, numBytes);
    DSP_FlushDataCache(wb->data_vaddr, numBytes);
    wb->nsamples = numBytes / 4;
    sWaveBufBytes[sNextBuf] = numBytes;
    ndspChnWaveBufAdd(0, wb);
    sNextBuf = (sNextBuf + 1) % NUM_WAVEBUFS;
}

static u32 queued_bytes(void) {
    u32 total = 0;
    int i;

    if (!sDspAvailable) {
        unsigned long long played = fake_played_bytes();
        return played >= sFakeQueued ? 0 : (u32) (sFakeQueued - played);
    }
    for (i = 0; i < NUM_WAVEBUFS; i++) {
        u8 status = sWaveBufs[i].status;
        if (status == NDSP_WBUF_QUEUED || status == NDSP_WBUF_PLAYING) {
            total += sWaveBufBytes[i];
            if (status == NDSP_WBUF_PLAYING) {
                u32 pos = ndspChnGetSamplePos(0) * 4;
                total -= (pos < sWaveBufBytes[i]) ? pos : sWaveBufBytes[i];
            }
        }
    }
    return total;
}

/*
 * What the game sees as still to play. With the large buffer, 50 ms less than is queued: the game sizes each audio
 * frame to top the output up to its usual level, so it settles with that much more queued, which covers a late
 * audio frame at the cost of the sound coming 50 ms later.
 */
u32 port_audio_output_remaining_bytes(void) {
    u32 queued;
    if (pv_active()) {
        return pv_output_remaining();
    }
    queued = queued_bytes();
    u32 cushion = sLargeBuffer > 0 ? (sFrequency / 20) * 4 : 0;
    return queued > cushion ? queued - cushion : 0;
}

/******************************** The Sound page ********************************/

enum { SOUND_ENGINE, SOUND_CORE, SOUND_RATE, SOUND_SMOOTH, SOUND_BUFFER, SOUND_ROWS };

/* A player's build (plat.h PLAT_DEBUG_TOOLS) shows only smooth resampling; the rest are performance switches, kept at
 * their defaults (settings.c). The page's functions number the rows shown; sound_row() gives the row of all of them. */
static int sound_hidden(int row) {
    return !PLAT_DEBUG_TOOLS && row != SOUND_SMOOTH;
}

static int sound_row(int i) {
    return options_visible_row(SOUND_ROWS, sound_hidden, i);
}

int sound_option_count(void) {
    return options_visible_count(SOUND_ROWS, sound_hidden);
}

const char *sound_option_label(int i) {
    // The rows that need a restart say so in their hint (sound_option_hint): "(restart)" made the labels too long.
    static const char *const sLabels[SOUND_ROWS] = { "Sound engine", "Mixing core", "Mixer rate", "Smooth resampling",
                                                     "Sound buffer" };
    i = sound_row(i);
    return (i >= 0 && i < SOUND_ROWS) ? sLabels[i] : "";
}

/* The rows the pause menu shows (plat/options.h): the others only change after a restart. */
int sound_option_in_race(int i) {
    i = sound_row(i);
    return i == SOUND_SMOOTH || i == SOUND_BUFFER;
}

/* The mixing core, rate and buffer rows are the CPU mixer's: with the DSP voices they say so and do nothing. */
static int cpu_mixer_only(int i) {
    // On an Old 3DS the mixing core moves the DSP voices' own CPU work too (the audio manager and the event thread,
    // see plat_init), so it is a choice there either way.
    if (i == SOUND_CORE && plat_old_3ds()) {
        return 0;
    }
    return (i == SOUND_CORE || i == SOUND_RATE || i == SOUND_BUFFER) && settings_get("sound_dsp", 1);
}

void sound_option_value(int i, char *out, int size) {
    i = sound_row(i);
    load_settings();
    if (cpu_mixer_only(i)) {
        snprintf(out, size, "Not used"); // The hint says why (sound_option_hint).
        return;
    }
    switch (i) {
        case SOUND_ENGINE:
            snprintf(out, size, "%s", settings_get("sound_dsp", 1) ? "DSP voices" : "CPU mixer");
            break;
        case SOUND_CORE:
            snprintf(out, size, "%s", settings_get("sound_core", 0) ? "System" : "Renderer");
            break;
        case SOUND_RATE:
            snprintf(out, size, "%s", settings_get("sound_rate", 0) ? "32 kHz" : "22 kHz");
            break;
        case SOUND_SMOOTH:
            snprintf(out, size, "%s", sSmooth ? "On" : "Off"); // The menus' switch, as every other on/off row
            break;
        case SOUND_BUFFER:
            snprintf(out, size, "%s", sLargeBuffer ? "Large" : "Normal");
            break;
        default:
            out[0] = '\0';
            break;
    }
}

const char *sound_option_hint(int i) {
    i = sound_row(i);
    if (cpu_mixer_only(i)) {
        return "Only for the CPU mixer engine";
    }
    switch (i) {
        case SOUND_ENGINE:
            return "Takes effect after a restart";
        case SOUND_CORE:
        case SOUND_RATE:
            return "CPU mixer; after a restart";
        case SOUND_SMOOTH:
            return "Softer, cleaner high notes";
        case SOUND_BUFFER:
            return "Large: fewer gaps, 50 ms later";
        default:
            return "";
    }
}

void sound_option_change(int i, int step) {
    (void) step; // Every row has two values.
    i = sound_row(i);
    load_settings();
    if (cpu_mixer_only(i)) {
        return;
    }
    switch (i) {
        case SOUND_ENGINE:
            settings_set("sound_dsp", !settings_get("sound_dsp", 1));
            break;
        case SOUND_CORE:
            settings_set("sound_core", !settings_get("sound_core", 0));
            break;
        case SOUND_RATE:
            settings_set("sound_rate", !settings_get("sound_rate", 0));
            break;
        case SOUND_SMOOTH:
            sSmooth = !sSmooth;
            settings_set("sound_smooth", sSmooth);
            if (sDspAvailable) {
                apply_interp();
            }
            break;
        case SOUND_BUFFER:
            sLargeBuffer = !sLargeBuffer;
            settings_set("sound_buffer", sLargeBuffer);
            break;
    }
}

/* For the test runs' results: core, rate, filter and buffer the sound is running with, e.g. "sys/22k/smooth". */
const char *plat_audio_setup(void) {
    static char sText[48];
    int systemCore = plat_3ds_audio_on_system_core();
    load_settings();
    if (pv_active()) {
        snprintf(sText, sizeof(sText), "%s/%s%s", pv_describe(), sSmooth ? "smooth" : "linear", systemCore ? "/sys" : "");
        return sText;
    }
    snprintf(sText, sizeof(sText), "%s/%uk/%s%s", systemCore ? "sys" : "rdp", (unsigned) (sFrequency / 1000),
             sSmooth ? "smooth" : "linear", sLargeBuffer > 0 ? "/large" : "");
    return sText;
}

/******************************** The DSP voices (voices.h) ********************************/

/*
 * libctru's ndsp internals (ndsp-internal.h): the DSP's shared memory regions, double buffered by frame. Region 7
 * holds the aux buses' samples: each frame the DSP writes the buses' sends into the region it owns (ndspBufferId),
 * and reads the application's returns (here: the N64 reverb of those sends) from the one the application fills
 * (ndspBufferCurId). libctru itself leaves these buses untouched ("TODO: call aux user callback").
 */
extern void *ndspVars[16][2];
extern u16 ndspFrameId, ndspBufferCurId, ndspBufferId;
#define NDSP_AUX_REGION 7
#define NDSP_OUTPUT_REGION 6
#define AUX_BUS_WORDS (4 * PV_FRAME_SAMPLES) /* front left, front right, back left, back right */

static ndspWaveBuf sVoiceBufs[PV_CHANNELS][2];
static volatile u32 sVoiceFrames;

static void voices_apply_interp(void) {
    int i;
    if (pv_active()) {
        for (i = 0; i < PV_CHANNELS; i++) {
            ndspChnSetInterp(i, sSmooth ? NDSP_INTERP_POLYPHASE : NDSP_INTERP_LINEAR);
        }
    }
}

/* Every DSP frame, on ndsp's thread: the voices' parameter changes, then the reverbs on the aux returns. */
/*
 * The HOME menu and sleep unload the DSP (libctru's APT handling); on the way back it is reloaded and libctru
 * resends its channel settings, but which samples go on playing is not reliable: voices cut out, and some played on
 * with libctru's bookkeeping of them lost. So the engine restarts its voices once the DSP runs again. The hook runs on
 * the APT thread before the DSP is back, so it only leaves a note for the frame callback.
 */
static volatile int sVoiceResumePending;
static volatile u32 sCbOnCore[2]; // P73 (DKR_NDSP_CORE, below): DSP frames run on core 0 and core 1

static void voices_apt_hook(APT_HookType hook, void *param) {
    (void) param;
    if (hook == APTHOOK_ONRESTORE || hook == APTHOOK_ONWAKEUP) {
        sVoiceResumePending = 1;
    }
}

static void voices_frame_run(void *arg) {
    static u16 sLastFrameId = 0xFFFF;
    int bus;
    (void) arg;

    // ndsp calls this from its loop even when it is not running a frame (ndspFrameId unchanged): skip those.
    if (ndspFrameId == sLastFrameId) {
        return;
    }
    sLastFrameId = ndspFrameId;
    sCbOnCore[svcGetProcessorID() == 1]++; // P73: DSP frames run, by core (the skipped calls aren't counted)
    if (sVoiceResumePending) {
        // Every channel is set up again from scratch (ndspChnReset sends the DSP its init-params flag too) rather
        // than merged with whatever the firmware restored, and the aux buses re-enabled (libctru does not resend
        // effect settings on a resume); then the engine restarts the voices that were playing.
        int i;
        sVoiceResumePending = 0;
        for (i = 0; i < PV_CHANNELS; i++) {
            ndspChnReset(i);
            ndspChnSetFormat(i, NDSP_FORMAT_MONO_PCM16);
            ndspChnSetInterp(i, sSmooth ? NDSP_INTERP_POLYPHASE : NDSP_INTERP_LINEAR);
        }
        for (i = 0; i < 2; i++) {
            ndspAuxSetEnable(i, true);
            ndspAuxSetFrontBypass(i, false);
            ndspAuxSetVolume(i, 1.0f);
        }
        pv_resync();
    }
    pv_frame_tick();
    if (ndspVars[NDSP_AUX_REGION][0] == NULL || ndspVars[NDSP_AUX_REGION][1] == NULL) {
        sVoiceFrames++;
        return;
    }
    for (bus = 0; bus < 2; bus++) {
        int *in = (int *) ndspVars[NDSP_AUX_REGION][ndspBufferId] + bus * AUX_BUS_WORDS;
        int *out = (int *) ndspVars[NDSP_AUX_REGION][ndspBufferCurId] + bus * AUX_BUS_WORDS;
        pv_aux_frame(bus, in, out, PV_FRAME_SAMPLES); // In place, or on a cached copy (DKR_AUX_FAST, P70 A1)
        memset(out + 2 * PV_FRAME_SAMPLES, 0, 2 * PV_FRAME_SAMPLES * sizeof(int));
    }
    if (sVoiceDump != NULL && ndspVars[NDSP_OUTPUT_REGION][ndspBufferId] != NULL) {
        // DKR_DUMP_AUDIO: the DSP's finished stereo output of the last frame.
        fwrite(ndspVars[NDSP_OUTPUT_REGION][ndspBufferId], 1, PV_FRAME_SAMPLES * 4, sVoiceDump);
    }
    sVoiceFrames++;
}

/*
 * P73 (DKR_NDSP_CORE, Old 3DS only, 2026-11-29; proposals/3ds-old3ds-untried-gains-p70.md A and 2.3,
 * proposals/3ds-old3ds-core-usage-breakdown.md): the callback's work (the voices' tick and both N64 reverb buses,
 * 5.3-5.5 ms of the game core a 30 fps frame before DKR_AUX_FAST) on the system core instead of the game's.
 *
 * libctru's ndsp thread (priority 0x18, created by ndspInit on the application's core) runs ndspSync, the callback,
 * then hands the DSP the frame (ndsp.c ndspThreadMain), so the callback's returns must be written before it returns.
 * A 3DS thread can't change core once created, and the bench needs the switch per race, so the thread stays where it
 * is: with DKR_NDSP_CORE=1 the callback wakes a helper on core 1 (same priority 0x18: above the renderer's backend,
 * the sound players and the GSP's work there) and sleeps until it is done, leaving core 0 to the game meanwhile. Only
 * two thread switches a DSP frame stay on core 0. The voices' state is the callback's alone (sVoices, the reverbs'
 * delay lines), the sound thread's events reach it through a cross-core lock (voices.c sLock, a LightSemaphore), the
 * reverb settings never change after alInit, and libctru's channel calls take their own locks, so running the same
 * code on the other core changes nothing it reads; only one of the two ever runs it (the ndsp thread waits).
 *
 * The risk is the deadline: the system core gives an application at most its share (80% with the two-core renderer)
 * in OS time slices, so a callback there can be held up. Counted per race (autorun_cores.txt "sound callback"): the
 * callbacks by core, the hand-over's mean and worst wall time (from the wake to done, as the ndsp thread sees it),
 * hand-overs over 3 ms (a DSP frame is 4.9 ms), the DSP's dropped frames (libctru ndspGetDroppedFrames: audio gaps),
 * and core 1's busy time with the callback added (mean and worst frame). The helper is only used while the system
 * core lends us 30% or more (the two-core renderer's share, plat_split_render_cores); otherwise, and on a New 3DS,
 * the callback runs where it always did. 1 is the Old 3DS default since Bench 20 (run 84, 2026-12-01) in the 30 fps
 * mode; the 60 fps mode keeps 0 (plat_common.c s60Defaults); 0 = the callback on core 0 as before.
 */
int plat_3ds_syscore_share(void);
#define NDSP_HELPER_MIN_SHARE 30
#define NDSP_HANDOFF_LATE_NS 3000000ULL
static LightSemaphore sCbGo, sCbDone;
static volatile int sCbHelper; // 0 not started, 1 running, -1 couldn't be created
static void *sCbArg;
static volatile u32 sCbHandoffs, sCbHandoffsLate;
static volatile unsigned long long sCbHandoffNs, sCbHandoffWorstNs;
extern volatile unsigned long long gPortSoundCore1Ns; // The callback's own time on core 1 (port_profile.c)
/* P75 U1: the part of it that preempted the renderer's backend mid-frame (both in gfx_split.c, the idle map) */
extern volatile unsigned long long gPortSoundCore1InBackendNs;
extern volatile int gGfxSplitBackendWorking;

/* The callback's work, timed (debug builds: PROF_SOUND_CALLBACK, ~200 calls a second). P56 K8, P72 B. */
static void voices_frame_timed(void *arg) {
#if PLAT_DEBUG_TOOLS
    unsigned long long start = plat_time_ns();
    unsigned long long ns;
    int core = svcGetProcessorID();
    int inBackend = core == 1 && gGfxSplitBackendWorking; // (the helper preempts it, so the flag holds meanwhile)
    voices_frame_run(arg);
    ns = plat_time_ns() - start;
    prof_add(PROF_SOUND_CALLBACK, ns);
    prof_count(PROF_SOUND_CALLBACKS, 1);
    prof_sound_in_walk(ns); // P72 B: taken out of the kind the walk was on, when it preempted it (its core only)
    if (core == 1) {
        gPortSoundCore1Ns += ns;
        if (inBackend) {
            gPortSoundCore1InBackendNs += ns;
        }
    }
#else
    voices_frame_run(arg);
#endif
}

static void ndsp_cb_helper(void *unused) {
    (void) unused;
    for (;;) {
        LightSemaphore_Acquire(&sCbGo, 1);
        voices_frame_timed(sCbArg);
        LightSemaphore_Release(&sCbDone, 1);
    }
}

/*
 * P75 U3/U4 (DKR_NDSP_CORE 2, proposals/3ds-old3ds-core-balance-u3-plan.md): the core chosen per DSP frame
 * (audio/sound_core.h sound_core_choose: core 1 when its backend isn't mid-frame, core 0 when it is idle, else the
 * frame governor's bias), counted by reason (the per-race line, the results' cb_ columns). DKR_NDSP_CORE_CHECK 1: each
 * chosen callback's DSP frame must run once on the chosen core (sCbOnCore before and after), and the reasons must add up
 * to the callbacks chosen; plat_check_report("sound core") once a race. 2 (rule K6): one callback's reason left out
 * once a race; must report wrong.
 */
/*
 * P91 (DKR_NDSP_CORE_3D, Old 3DS, default -1: as DKR_NDSP_CORE; proposals/3ds-o3ds-next-squeeze-p91.md): the sound
 * callback's core while frames are 3D. Bench 35 run 112: in Windmill Plains' heavy 3D races core 1 is busy 28-30 ms of
 * each 34.4 ms frame, all its 80% share gives (the renderer the longer side on 77-85% of frames), with the callback's
 * 4.3 ms a frame in that, while core 0 idles about 14 ms. 0 puts the callback back on core 0 for those frames only, 2
 * chooses per callback; 2D frames keep DKR_NDSP_CORE. DKR_NDSP_CORE_3D_CHECK 1: with 0 (or 1) every callback of a 3D
 * frame must have run on that core (sCbOnCore before and after); plat_check_report("sound core 3D") once a race, wrong
 * too when no 3D frame's callback was seen. 2 (rule K6): one callback a race is placed as in 2D; must report 1 wrong
 * (when the two modes differ). The choice and the verdict are audio/sound_core.h's (tools/sound_core_test.c).
 */
extern volatile int gGfx3dsStereoFrame;     // gfx_c3d.c: frames are drawn for both eyes
static int sCb3dWant = -1;                  // This DSP frame's DKR_NDSP_CORE_3D (-1: not a 3D frame, or the switch off)
static volatile int sCb3dBreakArmed;
static u32 sCb3dSeen, sCb3dWrong;           // Written by the ndsp thread only
static void ndsp_cb_3d_count(u32 before0, u32 before1) {
    u32 on0 = sCbOnCore[0] - before0, on1 = sCbOnCore[1] - before1;
    if (sCb3dWant != 0 && sCb3dWant != 1) {
        return;
    }
    sCb3dSeen++;
    if (sound_core_3d_wrong(sCb3dWant, on0, on1,
                            sCbHelper > 0 && plat_3ds_syscore_share() >= NDSP_HELPER_MIN_SHARE)) {
        sCb3dWrong++;
    }
}

static SoundCoreCounts sCbCounts;           // Written by the ndsp thread only (sound_core_count, no wait inside)
static unsigned int sCbBusyCount;
static volatile int sCbBreakArmed;
static int sCbReason = -1;                  // This DSP frame's reason (-1: not mode 2)

/* Whether this DSP frame's callback goes to the helper on core 1 (starting it the first time); with DKR_NDSP_CORE 2 the
 * reason is left in sCbReason. */
static int ndsp_cb_on_core1(void) {
    int mode = plat_old_3ds() ? plat_switch("DKR_NDSP_CORE", 1) : 0;
    int mode3d = plat_old_3ds() ? plat_switch("DKR_NDSP_CORE_3D", -1) : -1;
    sCbReason = -1;
    {
        int armed = sCb3dBreakArmed;
        mode = sound_core_3d_mode(mode, mode3d, gGfx3dsStereoFrame, &sCb3dWant, &armed);
        sCb3dBreakArmed = armed;
    }
    if (mode != 1 && mode != 2) {
        return 0;
    }
    if (sCbHelper < 0 || plat_3ds_syscore_share() < NDSP_HELPER_MIN_SHARE) {
        sCbReason = mode == 2 ? SOUND_HELPER_OFF : -1;
        return 0;
    }
    if (sCbHelper == 0) {
        LightSemaphore_Init(&sCbGo, 0, 1);
        LightSemaphore_Init(&sCbDone, 0, 1);
        // 0x18: the ndsp thread's own priority, above everything else of ours on that core.
        sCbHelper = threadCreate(ndsp_cb_helper, NULL, 16 * 1024, 0x18, 1, true) != NULL ? 1 : -1;
        plat_log("sound callback on the system core (DKR_NDSP_CORE %d): helper %s", mode,
                 sCbHelper > 0 ? "started (priority 0x18, core 1)" : "NOT started: the callback stays on core 0");
    }
    if (sCbHelper <= 0) {
        sCbReason = mode == 2 ? SOUND_HELPER_OFF : -1;
        return 0;
    }
    if (mode == 2) {
        sCbReason = sound_core_choose(gGfxSplitBackendWorking, plat_core0_idle(), gPlatSoundBias8, &sCbBusyCount);
        return sound_core_is_core1(sCbReason);
    }
    return 1;
}

/* The DSP frame callback, on libctru's ndsp thread (priority 0x18, the application's core: the game's). */
static void voices_frame(void *arg) {
    static u16 sSeenFrameId = 0xFFFF;
    unsigned long long start, ns;
    u32 before0 = sCbOnCore[0], before1 = sCbOnCore[1];
    int home = home_sound_on(), mayHand = 1;
    if (ndspFrameId == sSeenFrameId) {
        // (Not a new DSP frame: voices_frame_run skips it, cheaply, here as before.)
        voices_frame_timed(arg);
        return;
    }
    if (home) {
        mayHand = sound_home_enter(&sCbInFlight, &sCbHold); // DKR_HOME_SOUND: marked before the share is read
    }
    if (!mayHand || !ndsp_cb_on_core1()) {
        if (!mayHand) {
            sCbReason = -1; // Held: on this core, not counted as a choice
            sCb3dWant = -1;
        }
        sSeenFrameId = ndspFrameId;
        voices_frame_timed(arg);
        ndsp_cb_3d_count(before0, before1);
        if (sCbReason >= 0) { // P75 U3: counted after the frame ran (on this thread, no wait between: read whole)
            int armed = sCbBreakArmed;
            sound_core_count(&sCbCounts, sCbReason, before0, before1, sCbOnCore[0], sCbOnCore[1], &armed);
            sCbBreakArmed = armed;
        }
        if (home) {
            sound_home_leave(&sCbInFlight);
        }
        return;
    }
    sSeenFrameId = ndspFrameId;
    start = plat_time_ns();
    sCbArg = arg;
    LightSemaphore_Release(&sCbGo, 1);
    LightSemaphore_Acquire(&sCbDone, 1);
    ns = plat_time_ns() - start;
    sCbHandoffs++;
    sCbHandoffNs += ns;
    if (ns > sCbHandoffWorstNs) {
        sCbHandoffWorstNs = ns;
    }
    if (ns > NDSP_HANDOFF_LATE_NS) {
        sCbHandoffsLate++;
    }
    ndsp_cb_3d_count(before0, before1);
    if (sCbReason >= 0) { // P75 U3 (as above; the helper's frame is done)
        int armed = sCbBreakArmed;
        sound_core_count(&sCbCounts, sCbReason, before0, before1, sCbOnCore[0], sCbOnCore[1], &armed);
        sCbBreakArmed = armed;
    }
    if (home) {
        sound_home_leave(&sCbInFlight);
    }
}

/* P75 U3: the reasons' counts since the per-race window's start (plat.h). */
static SoundCoreCounts sCbCountsAt;
void plat_audio_callback_reasons(unsigned int out[5]) {
    int i;
    for (i = 0; i < SOUND_REASONS && i < 5; i++) {
        out[i] = sCbCounts.reasons[i] - sCbCountsAt.reasons[i];
    }
}

/*
 * The sound core checks' verdicts for the race's "chk" cells (plat.h; port_autorun.c record_result calls it just before
 * it takes the race's checks). Until build 15 plat_audio_callback_line made these reports, and the bench writes that
 * line after it has taken the checks: Bench 37 run 119's sound core 3D rows read "chk 1 / 0" while the line itself said
 * "12798 compared, 0 on the wrong core" and, broken on purpose, "1 on the wrong core, WRONG". Once a race: a second
 * call before the next window (reset 1) reports nothing.
 */
static u32 s3dSeenAt, s3dWrongAt;
static int sCbChecksReported;
void plat_audio_checks_report(void) {
    if (!plat_old_3ds() || sCbChecksReported) {
        return;
    }
    sCbChecksReported = 1;
    if (plat_switch("DKR_NDSP_CORE", 1) == 2 && plat_switch("DKR_NDSP_CORE_CHECK", 0) && sCbOnCore[0] + sCbOnCore[1]) {
        plat_check_report("sound core", sound_core_wrong(&sCbCounts, &sCbCountsAt));
    }
    if (plat_switch("DKR_NDSP_CORE_3D", -1) >= 0 && plat_switch("DKR_NDSP_CORE_3D_CHECK", 0)) {
        // (No 3D frame's callback seen: nothing was checked, which must not read as a pass.)
        plat_check_report("sound core 3D", sCb3dSeen == s3dSeenAt || sCb3dWrong != s3dWrongAt);
    }
}

/* The per-race line (port_profile.c prof_core_breakdown; reset 1 starts the window): "" when no callback ran. */
int plat_audio_callback_line(int reset, char *out, int size) {
    static u32 sCore0At, sCore1At, sHandoffsAt, sLateAt, sDroppedAt;
    static unsigned long long sHandoffNsAt;
    u32 dropped = sDspAvailable ? ndspGetDroppedFrames() : 0;
    u32 core0 = sCbOnCore[0] - sCore0At, core1 = sCbOnCore[1] - sCore1At, handoffs = sCbHandoffs - sHandoffsAt;
    int n = 0;
    if (reset) {
        sCbCountsAt = sCbCounts; // P75 U3 (the game's core: the ndsp thread, above it there, never stops mid-count)
        sCbBreakArmed = plat_switch("DKR_NDSP_CORE_CHECK", 0) >= 2;
        sCb3dBreakArmed = plat_switch("DKR_NDSP_CORE_3D_CHECK", 0) >= 2;
        s3dSeenAt = sCb3dSeen;
        s3dWrongAt = sCb3dWrong;
        sCbChecksReported = 0;
        sCore0At = sCbOnCore[0];
        sCore1At = sCbOnCore[1];
        sHandoffsAt = sCbHandoffs;
        sLateAt = sCbHandoffsLate;
        sHandoffNsAt = sCbHandoffNs;
        sCbHandoffWorstNs = 0;
        sDroppedAt = dropped;
        return 0;
    }
    if (size > 0) {
        out[0] = '\0';
    }
    if (core0 + core1 == 0 || size <= 0) {
        return 0;
    }
    n = snprintf(out, size,
                 "sound callback (DKR_NDSP_CORE %d): %lu on core 0, %lu on core 1; hand-overs %lu, mean %.2f worst %.2f "
                 "ms, over 3 ms %lu; DSP dropped frames %lu",
                 plat_switch("DKR_NDSP_CORE", 1), (unsigned long) core0, (unsigned long) core1,
                 (unsigned long) handoffs, handoffs ? (sCbHandoffNs - sHandoffNsAt) / 1e6 / handoffs : 0.0,
                 sCbHandoffWorstNs / 1e6, (unsigned long) (sCbHandoffsLate - sLateAt),
                 (unsigned long) (dropped - sDroppedAt));
    if (n < size && plat_old_3ds() && plat_switch("DKR_NDSP_CORE", 1) == 2) {
        // P75 U3: the reasons (also in the governor's line), and the check
        unsigned int cb[5];
        int check = plat_switch("DKR_NDSP_CORE_CHECK", 0);
        plat_audio_callback_reasons(cb);
        n += snprintf(out + n, size - n, "; chosen: core 1 idle %u, core 0 idle %u, both busy to core 1 %u, to core 0 %u, "
                      "helper off %u", cb[0], cb[1], cb[2], cb[3], cb[4]);
        if (check && n < size) {
            int wrong = sound_core_wrong(&sCbCounts, &sCbCountsAt); // (reported by plat_audio_checks_report)
            n += snprintf(out + n, size - n, "; sound core check%s: %u chosen, %u misplaced, %s",
                          check >= 2 ? " (broken on purpose)" : "", sCbCounts.chosen - sCbCountsAt.chosen,
                          sCbCounts.misplaced - sCbCountsAt.misplaced, wrong ? "WRONG" : "ok");
        }
    }
    if (n < size && plat_old_3ds() && plat_switch("DKR_NDSP_CORE_3D", -1) >= 0) {
        int check = plat_switch("DKR_NDSP_CORE_3D_CHECK", 0);
        u32 seen = sCb3dSeen - s3dSeenAt, wrong = sCb3dWrong - s3dWrongAt;
        n += snprintf(out + n, size - n, "; in 3D frames (DKR_NDSP_CORE_3D %d): %lu callbacks",
                      plat_switch("DKR_NDSP_CORE_3D", -1), (unsigned long) seen);
        if (check && n < size) {
            // (plat_audio_checks_report makes the report, with no callback seen as wrong too)
            n += snprintf(out + n, size - n, "; sound core 3D check%s: %lu compared, %lu on the wrong core, %s",
                          check >= 2 ? " (broken on purpose)" : "", (unsigned long) seen, (unsigned long) wrong,
                          wrong || seen == 0 ? "WRONG" : "ok");
        }
    }
    return n < size ? n : size - 1;
}

int pv_backend_init(unsigned synthRate) {
    const char *dump = plat_getenv("DKR_DUMP_AUDIO");
    int i;
    (void) synthRate;

    if (!sDspAvailable) {
        return 0;
    }
    for (i = 0; i < PV_CHANNELS; i++) {
        ndspChnReset(i);
        ndspChnSetFormat(i, NDSP_FORMAT_MONO_PCM16);
        ndspChnSetInterp(i, sSmooth ? NDSP_INTERP_POLYPHASE : NDSP_INTERP_LINEAR);
    }
    for (i = 0; i < 2; i++) {
        ndspAuxSetEnable(i, true);
        ndspAuxSetFrontBypass(i, false);
        ndspAuxSetVolume(i, 1.0f);
    }
    if (dump != NULL && dump[0] != '\0') {
        char path[256];
        snprintf(path, sizeof(path), "%s/%s", plat_data_dir(), dump);
        sVoiceDump = fopen(path, "wb");
        if (sVoiceDump != NULL) {
            setvbuf(sVoiceDump, NULL, _IOFBF, 64 * 1024);
            plat_log("audio: dumping the DSP output to %s", path);
        }
    }
    ndspSetCallback(voices_frame, NULL);
    aptHook(&sVoiceAptCookie, voices_apt_hook, NULL);
    plat_log("audio: DSP voices on %d channels, %lu KB of linear memory left for textures", PV_CHANNELS,
             (unsigned long) (linearSpaceFree() / 1024));
    return 1;
}

void *pv_backend_alloc(unsigned bytes) {
    return linearAlloc((bytes + 31) & ~31u);
}

void pv_backend_free(void *data) {
    if (data != NULL) {
        linearFree(data);
    }
}

void pv_backend_commit(const void *data, unsigned bytes) {
    DSP_FlushDataCache(data, bytes);
}

void pv_backend_play(int channel, const s16 *head, unsigned headSamples, const s16 *loop, unsigned loopSamples,
                     float rate, const float mix[PV_MIX_COUNT]) {
    ndspWaveBuf *first = &sVoiceBufs[channel][0];
    ndspWaveBuf *second = &sVoiceBufs[channel][1];

    ndspChnWaveBufClear(channel);
    ndspChnSetRate(channel, rate);
    ndspChnSetMix(channel, (float *) mix);
    if (headSamples != 0) {
        memset(first, 0, sizeof(*first));
        first->data_vaddr = head;
        first->nsamples = headSamples;
        first->status = NDSP_WBUF_DONE;
        ndspChnWaveBufAdd(channel, first);
    }
    if (loopSamples != 0) {
        memset(second, 0, sizeof(*second));
        second->data_vaddr = loop;
        second->nsamples = loopSamples;
        second->looping = true;
        second->status = NDSP_WBUF_DONE;
        ndspChnWaveBufAdd(channel, second);
    }
}

void pv_backend_stop(int channel) {
    ndspChnWaveBufClear(channel);
}

void pv_backend_set_rate(int channel, float rate) {
    ndspChnSetRate(channel, rate);
}

void pv_backend_set_mix(int channel, const float mix[PV_MIX_COUNT]) {
    ndspChnSetMix(channel, (float *) mix);
}

unsigned pv_backend_frames(void) {
    return sVoiceFrames;
}
