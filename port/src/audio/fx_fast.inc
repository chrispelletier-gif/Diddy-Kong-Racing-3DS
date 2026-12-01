/*
 * U2 (DKR_FX_FAST, proposals/3ds-old3ds-unified-pipeline-plan.md): fx_process (fx_ref.inc) rewritten for speed with
 * the same integer results in the same order. On an Old 3DS the reverb arithmetic was ~4.5 ms of every 33 ms (the
 * reverb-off row). What changed, and why each is exact:
 *  - The delay line is read and written as one or two block copies split at the wrap, not sample by sample with a
 *    wrap test. Same samples, same places; a tap that isn't inside the line the way the old loop expects (never
 *    seen) goes the old way.
 *  - A section's feed forward, feed back, low pass and gain run in one pass over the samples instead of four, with
 *    each sample's steps in the old order (feed forward, feed back from the fed-forward value, low pass, gain).
 *    The loop is built once for each combination of steps a section has, so it has no tests inside.
 *  - The old feed forward write of the output tap (sections without chorus or low pass) is left out: the same tap
 *    is written again with the same values after the feed back write, and nothing reads the line in between.
 *  - Saturation with the ARM's SSAT (one instruction) where the compiler has it; the same clamp otherwise.
 * The chorus (resampled output tap) keeps its float arithmetic exactly as it was.
 *
 * Included by voices.c after fx_ref.inc (it uses mix_q15's arithmetic, mod_func and ring_load), and by
 * port/tools/fx_fast_test.c. DKR_FX_FAST_CHECK (voices.c) and the test compare it with fx_process.
 */
#if defined(__ARM_FEATURE_SAT) && __ARM_FEATURE_SAT
// arm_acle.h's __ssat, without the header (the game's files are built without the C library's include path).
#define FXF_SAT16(v) __builtin_arm_ssat((v), 16)
#else
#define FXF_SAT16(v) ((s32) clamp_s16(v))
#endif

/* Rule K6 for DKR_FX_FAST_CHECK=2 and the test's break: the first section's feed back write is left out. */
static s32 sFxFastBreak;

/* mix_q15 on values that are already 16 bit: dst + src * gain / 32768, saturated. */
static inline __attribute__((always_inline)) s32 fxf_mix(s32 dst, s32 src, s32 gain) {
    return FXF_SAT16(dst + ((src * gain) >> 15));
}

/*
 * ring_load and ring_save as block copies. ring_ptr adds the line's length once to a tap before the start; then each
 * sample wraps once at the end. A tap from the start to one length past the end does exactly that in chunks; any
 * other (outside the line even after ring_ptr, which the old loop would read or write out of the line) goes the old
 * way so it does the same.
 */
static inline s16 *fxf_ring_start(ALFx *r, s16 *ptr) {
    s16 *base = r->base;
    if (ptr < base) {
        ptr += r->length;
    }
    if (ptr < base || ptr - (base + r->length) >= (s32) r->length) {
        return NULL;
    }
    return ptr;
}

static void fxf_ring_load(ALFx *r, s16 *from, s16 *buf, s32 count) {
    s16 *end = &r->base[r->length];
    s16 *p = fxf_ring_start(r, from);
    if (p == NULL) {
        ring_load(r, from, buf, count);
        return;
    }
    while (count > 0) {
        s32 n;
        if (p >= end) {
            p -= r->length;
        }
        n = end - p;
        if (n > count) {
            n = count;
        }
        memcpy(buf, p, n * sizeof(s16));
        buf += n;
        p += n;
        count -= n;
    }
}

static void fxf_ring_save(ALFx *r, s16 *to, const s16 *buf, s32 count) {
    s16 *end = &r->base[r->length];
    s16 *p = fxf_ring_start(r, to);
    if (p == NULL) {
        ring_save(r, to, buf, count);
        return;
    }
    while (count > 0) {
        s32 n;
        if (p >= end) {
            p -= r->length;
        }
        n = end - p;
        if (n > count) {
            n = count;
        }
        memcpy(p, buf, n * sizeof(s16));
        buf += n;
        p += n;
        count -= n;
    }
}

/* load_output_buffer with the block copies; the chorus arithmetic is the same, line for line. */
static void fxf_load_output(ALFx *r, ALDelay *d, s16 *buf, s32 count, f32 rateScale) {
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
        fxf_ring_load(r, &r->input[-(d->output - d->rsdelta)], src, n + 2);
        pos = 0;
        for (i = 0; i < count; i++) {
            s32 k = (s32) pos;
            f32 frac = pos - (f32) k;
            buf[i] = (s16) (src[k] + (src[k + 1] - src[k]) * frac);
            pos += fratio;
        }
        d->rsdelta += n - count;
    } else {
        fxf_ring_load(r, &r->input[-d->output], buf, count);
    }
}

/*
 * One section's per-sample steps in one pass: b1 is the input tap, b2 the output tap, out the reverb's output. The
 * flags are constants at each call, so each combination gets its own loop.
 */
static inline __attribute__((always_inline)) s32 fxf_pass(s16 *b1, s16 *b2, s16 *out, s32 count, s32 ff, s32 fb,
                                                         s32 gain, s32 lpGain, s32 lpCoef, s32 lpPrev, const int hasFf,
                                                         const int hasFb, const int hasLp, const int hasGain) {
    s32 i;
    for (i = 0; i < count; i++) {
        s32 x2 = b2[i];
        if (hasFf) {
            x2 = fxf_mix(x2, b1[i], ff);
        }
        if (hasFb) {
            b1[i] = (s16) fxf_mix(b1[i], x2, fb);
        }
        if (hasLp) {
            // low_pass: y = (gain x + fc y') / 16384, the same int arithmetic (wraps as it did with -fwrapv).
            lpPrev = FXF_SAT16((x2 * lpGain + lpPrev * lpCoef) >> 14);
            x2 = lpPrev;
        }
        if (hasFf || hasLp) {
            b2[i] = (s16) x2;
        }
        if (hasGain) {
            out[i] = (s16) fxf_mix(out[i], x2, gain);
        }
    }
    return lpPrev;
}

#define FXF_PASS(ffOn, fbOn, lpOn, gOn)                                                                              \
    case ((ffOn) | (fbOn) << 1 | (lpOn) << 2 | (gOn) << 3):                                                            \
        return fxf_pass(b1, b2, out, count, ff, fb, gain, lpGain, lpCoef, lpPrev, ffOn, fbOn, lpOn, gOn)

static s32 fxf_section(s16 *b1, s16 *b2, s16 *out, s32 count, s32 ff, s32 fb, s32 gain, s32 hasLp, s32 lpGain,
                       s32 lpCoef, s32 lpPrev) {
    switch ((ff != 0) | (fb != 0) << 1 | (hasLp != 0) << 2 | (gain != 0) << 3) {
        FXF_PASS(0, 0, 0, 0);
        FXF_PASS(1, 0, 0, 0);
        FXF_PASS(0, 1, 0, 0);
        FXF_PASS(1, 1, 0, 0);
        FXF_PASS(0, 0, 1, 0);
        FXF_PASS(1, 0, 1, 0);
        FXF_PASS(0, 1, 1, 0);
        FXF_PASS(1, 1, 1, 0);
        FXF_PASS(0, 0, 0, 1);
        FXF_PASS(1, 0, 0, 1);
        FXF_PASS(0, 1, 0, 1);
        FXF_PASS(1, 1, 0, 1);
        FXF_PASS(0, 0, 1, 1);
        FXF_PASS(1, 0, 1, 1);
        FXF_PASS(0, 1, 1, 1);
        FXF_PASS(1, 1, 1, 1);
    }
    return lpPrev;
}
#undef FXF_PASS

static void fx_process_fast(ALFx *r, int *left, int *right, s32 count, f32 rateScale) {
    s16 input[FX_MAX], output[FX_MAX], bufA[FX_MAX], bufB[FX_MAX];
    s16 *buff1 = bufA, *buff2 = bufB;
    s16 *prevOut = NULL;
    s32 i, s, fbWrites = 0;

    if (!alFXEnabled || r->section_count == 0 || r->length == 0) {
        fx_process(r, left, right, count, rateScale);
        return;
    }
    // .707 L + .707 R into the delay line, as the RSP's two mixes (0xda83 then 0x5a82) do.
    for (i = 0; i < count; i++) {
        s32 l = FXF_SAT16(left[i]);
        s32 rr = FXF_SAT16(right[i]);
        input[i] = (s16) fxf_mix(fxf_mix(l, l, (s16) 0xDA83), rr, 0x5A82);
    }
    __builtin_memset(output, 0, count * sizeof(s16));
    fxf_ring_save(r, r->input, input, count);

    for (s = 0; s < r->section_count; s++) {
        ALDelay *d = &r->delay[s];
        s16 *inPtr = &r->input[-(s32) d->input];
        s16 *outPtr = &r->input[-(s32) d->output];
        ALLowPass *lp = d->lp;
        s32 lpPrev = 0, lpGain = 0, lpCoef = 0;
        if (inPtr == prevOut) {
            s16 *t = buff1;
            buff1 = buff2;
            buff2 = t;
        } else {
            fxf_ring_load(r, inPtr, buff1, count);
        }
        fxf_load_output(r, d, buff2, count, rateScale);
        if (lp != NULL) {
            lpPrev = lp->first ? 0 : ((s16 *) lp->fstate)[3];
            lpGain = lp->fgain;
            lpCoef = lp->fcvec.fccoef[8];
            lp->first = 0;
        }
        lpPrev = fxf_section(buff1, buff2, output, count, d->ffcoef, d->fbcoef, d->gain, lp != NULL, lpGain, lpCoef,
                             lpPrev);
        if (lp != NULL) {
            ((s16 *) lp->fstate)[3] = (s16) lpPrev;
        }
        if (d->fbcoef && !(sFxFastBreak && fbWrites++ == 0)) {
            fxf_ring_save(r, inPtr, buff1, count);
        }
        if (d->rs == NULL) {
            fxf_ring_save(r, outPtr, buff2, count);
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
