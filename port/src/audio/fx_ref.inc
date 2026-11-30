/*
 * The N64 reverb (alFxPull, reverb.c) as sample arithmetic: the reference version, as pv_aux_process ran it before
 * DKR_FX_FAST (fx_fast.inc). Included by voices.c and by port/tools/fx_fast_test.c, which checks the two against each
 * other in an ARM11; the includer gives clamp_s16, the ALFx types and alFXEnabled.
 *
 * alFxPull (reverb.c) as sample arithmetic instead of RSP commands, on the same ALFx delay line and sections that
 * alFxNew set up (their lengths scaled to the DSP's rate by port_fx_rate_scale). Each section reads the line at
 * two taps, feeds forward and back, optionally modulates (chorus) and low passes, and adds to the output; the
 * output goes to both returns. The RSP's saturating 16 bit arithmetic is kept so the sound matches.
 */
#define FX_MAX 256

static inline s16 mix_q15(s16 dst, s32 src, s16 gain) {
    return clamp_s16(dst + ((src * gain) >> 15));
}

static s16 *ring_ptr(ALFx *r, s16 *ptr) {
    if (ptr < r->base) {
        ptr += r->length;
    }
    return ptr;
}

static void ring_load(ALFx *r, s16 *from, s16 *buf, s32 count) {
    s16 *end = &r->base[r->length];
    s32 i;
    from = ring_ptr(r, from);
    for (i = 0; i < count; i++) {
        if (from >= end) {
            from -= r->length;
        }
        buf[i] = *from++;
    }
}

static void ring_save(ALFx *r, s16 *to, const s16 *buf, s32 count) {
    s16 *end = &r->base[r->length];
    s32 i;
    to = ring_ptr(r, to);
    for (i = 0; i < count; i++) {
        if (to >= end) {
            to -= r->length;
        }
        *to++ = buf[i];
    }
}

/* reverb.c's _doModFunc: a triangle wave scaled by the chorus depth. rsinc is per sample at the game's rate. */
static f32 mod_func(ALDelay *d, s32 count, f32 rateScale) {
    f32 val;
    d->rsval += d->rsinc * rateScale * count;
    d->rsval = (d->rsval > 2.0f) ? d->rsval - 4.0f : d->rsval;
    val = (d->rsval < 0) ? -d->rsval : d->rsval;
    val -= 1.0f;
    return d->rsgain * val;
}

static void load_output_buffer(ALFx *r, ALDelay *d, s16 *buf, s32 count, f32 rateScale) {
    if (d->rs != NULL) {
        s16 src[FX_MAX * 2 + 4];
        s32 length = d->output - d->input;
        f32 delta = mod_func(d, count, rateScale) / (f32) length;
        f32 fratio, fincount, pos;
        s32 n, i;
        delta = (f32) ((s32) (delta * 32768.0f)) / 32768.0f;
        fratio = 1.0f - delta;
        fincount = d->rs->delta + fratio * (f32) count;
        n = (s32) fincount;
        d->rs->delta = fincount - (f32) n;
        if (n > FX_MAX * 2) {
            n = FX_MAX * 2;
        }
        ring_load(r, &r->input[-(d->output - d->rsdelta)], src, n + 2);
        pos = 0;
        for (i = 0; i < count; i++) {
            s32 k = (s32) pos;
            f32 frac = pos - (f32) k;
            buf[i] = (s16) (src[k] + (src[k + 1] - src[k]) * frac);
            pos += fratio;
        }
        d->rsdelta += n - count;
    } else {
        ring_load(r, &r->input[-d->output], buf, count);
    }
}

/* A one pole low pass (aPoleFilter with the coefficients _init_lpfilter builds): y = (gain x + fc y') / 16384. */
static void low_pass(ALLowPass *lp, s16 *buf, s32 count) {
    s16 *state = (s16 *) lp->fstate;
    s32 prev = lp->first ? 0 : state[3];
    s32 fc = lp->fcvec.fccoef[8];
    s32 i;
    lp->first = 0;
    for (i = 0; i < count; i++) {
        prev = clamp_s16((buf[i] * lp->fgain + prev * fc) >> 14);
        buf[i] = (s16) prev;
    }
    state[3] = (s16) prev;
}

extern u8 alFXEnabled;

static void fx_process(ALFx *r, int *left, int *right, s32 count, f32 rateScale) {
    s16 input[FX_MAX], output[FX_MAX], bufA[FX_MAX], bufB[FX_MAX];
    s16 *buff1 = bufA, *buff2 = bufB;
    s16 *prevOut = NULL;
    s32 i, s;

    if (!alFXEnabled) {
        // As reverb.c does with the effect off, what the voices sent to it goes on to the main mix dry.
        for (i = 0; i < count; i++) {
            left[i] = clamp_s16(left[i]);
            right[i] = clamp_s16(right[i]);
        }
        return;
    }
    if (r->section_count == 0 || r->length == 0) {
        for (i = 0; i < count; i++) {
            left[i] = right[i] = 0;
        }
        return;
    }
    // .707 L + .707 R into the delay line, as the RSP's two mixes (0xda83 then 0x5a82) do.
    for (i = 0; i < count; i++) {
        s16 l = clamp_s16(left[i]);
        s16 rr = clamp_s16(right[i]);
        input[i] = mix_q15(mix_q15(l, l, (s16) 0xDA83), rr, 0x5A82);
        output[i] = 0;
    }
    ring_save(r, r->input, input, count);

    for (s = 0; s < r->section_count; s++) {
        ALDelay *d = &r->delay[s];
        s16 *inPtr = &r->input[-(s32) d->input];
        s16 *outPtr = &r->input[-(s32) d->output];
        if (inPtr == prevOut) {
            s16 *t = buff1;
            buff1 = buff2;
            buff2 = t;
        } else {
            ring_load(r, inPtr, buff1, count);
        }
        load_output_buffer(r, d, buff2, count, rateScale);
        if (d->ffcoef) {
            for (i = 0; i < count; i++) {
                buff2[i] = mix_q15(buff2[i], buff1[i], d->ffcoef);
            }
            if (d->rs == NULL && d->lp == NULL) {
                ring_save(r, outPtr, buff2, count);
            }
        }
        if (d->fbcoef) {
            for (i = 0; i < count; i++) {
                buff1[i] = mix_q15(buff1[i], buff2[i], d->fbcoef);
            }
            ring_save(r, inPtr, buff1, count);
        }
        if (d->lp != NULL) {
            low_pass(d->lp, buff2, count);
        }
        if (d->rs == NULL) {
            ring_save(r, outPtr, buff2, count);
        }
        if (d->gain) {
            for (i = 0; i < count; i++) {
                output[i] = mix_q15(output[i], buff2[i], d->gain);
            }
        }
        prevOut = &r->input[d->output];
    }
    r->input += count;
    if (r->input > &r->base[r->length]) {
        r->input -= r->length;
    }
    for (i = 0; i < count; i++) {
        left[i] = right[i] = output[i];
    }
}
