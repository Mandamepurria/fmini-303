/* SPDX-License-Identifier: GPL-3.0-only
 * WAVET: a wavetable engine (engine 18). Two table oscillators, a sub sine, a state-variable low-pass, eight phase warps.
 * Original: the sixteen tables are made by tools/gen_wavet.py from formulas (nothing from Serum, Shrub or any other synth).
 *
 * The oscillators read WAVET_TAB (eng_wavet_tables.h): a table of 8 frames, each in three band-limited versions (128, 64,
 * 32 samples), chosen by the pitch. A note reads two neighbouring frames at once (POS, and the shape modulation: ENV / LFO
 * -> SHP of the part sweep it) with the same four-point cubic interpolation, then blends them. Integers only; the
 * only per-sample multiplies are 32 bit.
 *
 * EDIT 1: E0 TABLE (16)  E1 POS 0..127 (the frame, interpolated)  E2 WARP  E3 AMT (the warp's depth)
 * EDIT 2: E4 CUT  E5 RES  E6 DTN (0 = one oscillator; else a second one, detuned by DTN^2 / 32 cents)  E7 SUB (a sine an octave down)
 * WARP: 0 OFF, 1 SYNC (the phase runs 1..9 times faster and restarts), 2 BEND+ and 3 BEND- (the cycle is pushed early / late),
 * 4 MIRROR (the cycle is read forward and back), 5 SQUEEZE (the cycle is played faster, then held), 6 FM (the phase is
 * modulated by a sine of itself), 7 BIT (the phase is quantised: 128 .. 8 steps).
 * State of a voice: ph[0] ph[1] the oscillators, ph[2] the sub; s[0] s[1] the filter, s[2] the DC blocker. */
#include "eng_wavet_tables.h"
#include "eng_wavet_presets.h"

#define ENGI_WAVET 18u                  /* engines.c ENGINES[] (append-only) */
#define WT_MIP0_INC ((uint32_t)((((uint64_t)(FS / 2u / 36u)) << 32) / FS))    /* the note where mip 0 stops: Nyquist / 36 */
#define WT_MIP1_INC ((uint32_t)((((uint64_t)(FS / 2u / 18u)) << 32) / FS))    /* mip 1: Nyquist / 18 */

static inline int32_t wt_cubic(const int16_t *a, const int16_t *b, uint32_t ph, uint32_t k, uint32_t mask, int32_t ff)
{
    uint32_t i = ph >> (32u - k);
    int32_t t = (int32_t)((ph << k) >> 17);             /* the fraction, Q15 */
    int32_t t2 = (t * t) >> 15, t3 = (t2 * t) >> 15;
    int32_t w0 = (2 * t2 - t3 - t) >> 1, w1 = (3 * t3 - 5 * t2 + 65536) >> 1, w2 = (4 * t2 - 3 * t3 + t) >> 1, w3 = (t3 - t2) >> 1;
    uint32_t i0 = (i - 1u) & mask, i1 = i, i2 = (i + 1u) & mask, i3 = (i + 2u) & mask;
    int32_t ya = (w0 * a[i0] + w1 * a[i1] + w2 * a[i2] + w3 * a[i3]) >> 15;
    if (ff) {
        int32_t yb = (w0 * b[i0] + w1 * b[i1] + w2 * b[i2] + w3 * b[i3]) >> 15;
        ya += ((yb - ya) * ff) >> 8;
    }
    return ya;
}

/* the warp: the phase the table is read at */
static inline uint32_t wt_warp(uint32_t ph, uint32_t mode, int32_t amt)
{
    uint32_t x;
    switch (mode) {
    case 1: {                                           /* SYNC: ph * (1 + amt / 16), amt 0..127 -> up to x8.9 */
        uint32_t r = 256u + (uint32_t)amt * 16u;        /* Q8 */
        return ph * (r >> 8) + (ph >> 8) * (r & 255u);
    }
    case 2:                                             /* BEND+ */
    case 3:                                             /* BEND- */
        x = ph >> 16;
        {
            int32_t d = (int32_t)((((x * (65535u - x)) >> 16) * (uint32_t)amt) >> 7);   /* (a shift: no divide in the sample loop) */
            return ((uint32_t)((int32_t)x + (mode == 2u ? d : -d))) << 16;
        }
    case 4: {                                           /* MIRROR: forward, then back, by amt */
        int32_t f = (int32_t)(ph >> 16), tr = f < 32768 ? f * 2 : (65535 - f) * 2;
        return (uint32_t)(f + (((tr - f) * amt) >> 7)) << 16;
    }
    case 5: {                                           /* SQUEEZE: the cycle in 1 / (1 + amt / 14) of its time, then held */
        uint32_t q = 128u + (uint32_t)amt * 9u;
        uint32_t y = (ph >> 16) * q >> 7;
        return (y > 65535u ? 65535u : y) << 16;
    }
    case 6:                                             /* FM: a sine of the phase itself */
        return ph + (uint32_t)(sine_i(ph) * amt * 512);   /* |.| < 2^31 */
    case 7: {                                           /* BIT: 128 steps (amt 0) .. 8 steps (amt 127) */
        uint32_t sh = 25u + ((uint32_t)amt >> 5);
        return (ph >> sh) << sh;
    }
    default:
        return ph;
    }
}

static void wavet_note_on(track_t *t, voice_t *v)
{
    (void)t;
    v->ph[0] = 0;
    v->ph[1] = 0x40000000u;
    v->ph[2] = 0;
    v->s[0] = v->s[1] = v->s[2] = 0;
}

static __attribute__((noinline)) void wavet_render(track_t *t, voice_t *v, int32_t *out, uint32_t n, const vmod_t *m)
{
    const int16_t *p = t->p;
    uint32_t tab = (uint32_t)clamp(p[P_E0], 0, WAVET_NTAB - 1), mode = (uint32_t)clamp(p[P_E2], 0, 7), i;
    int32_t amt = clamp(p[P_E3], 0, 127), dtn = clamp(p[P_E6], 0, 127), sub = clamp(p[P_E7], 0, 127);
    int32_t pos = clamp((clamp(p[P_E1], 0, 127) << 8) + (m->shape - (64 << 8)), 0, 127 << 8);
    int32_t fx = (pos * 7) / 127;                       /* the frame, Q8 */
    uint32_t fi = (uint32_t)fx >> 8;
    int32_t ff = fx & 255;
    int32_t cut = (p[P_E4] << 8) + m->cutoff + (((v->pitch16 - 60 * 16) * 12));
    uint32_t inc1 = m->inc, inc2 = dtn ? cents_inc(m->pitch16, dtn * dtn / 32, m->fine) : inc1;
    uint32_t imax = inc1 > inc2 ? inc1 : inc2, mip = imax > WT_MIP1_INC ? 2u : imax > WT_MIP0_INC ? 1u : 0u;
    uint32_t k, mask, off;
    const int16_t *fa, *fb;
    tsvf_t flt;
    uint32_t ph0 = v->ph[0], ph1 = v->ph[1], ph2 = v->ph[2];
    int32_t ic1 = v->s[0], ic2 = v->s[1], dcq = v->s[2];
    int32_t subg = sub * 129;
    if (fi > 6u) {
        fi = 6u;
        ff = 256;
    }
    if (mode == 1u || mode == 6u || mode == 7u)         /* these add harmonics: a smaller mip keeps them from folding back */
        mip += mip < 2u && amt > 20;
    k = 7u - mip;
    mask = (1u << k) - 1u;
    off = mip == 0u ? 0u : mip == 1u ? 128u : 192u;
    fa = &WAVET_TAB[((tab * 8u + fi) * WAVET_FSZ) + off];
    fb = &WAVET_TAB[((tab * 8u + fi + 1u) * WAVET_FSZ) + off];
    if (ff >= 256) {                                    /* the last frame: a alone */
        fa = fb;
        ff = 0;
    }
    tsvf_coef(&flt, cut, p[P_E5]);
    for (i = 0; i < n; i++) {
        int32_t s = wt_cubic(fa, fb, wt_warp(ph0, mode, amt), k, mask, ff), y, ay;
        if (dtn) {
            s = (s * 20480) >> 15;
            s += (wt_cubic(fa, fb, wt_warp(ph1, mode, amt), k, mask, ff) * 20480) >> 15;
        }
        if (sub)
            s += mulq15(sine_i(ph2), subg);
        ph0 += inc1;
        ph1 += inc2;
        ph2 += inc1 >> 1;
        y = tsvf_lp(&flt, s >> 1, &ic1, &ic2);
        ay = y < 0 ? -y : y;
        if (ay > 16000) {                               /* the knee of the other engines: only resonance peaks saturate */
            ay = 16000 + (softclip((ay - 16000) * 2) >> 1);
            y = y < 0 ? -ay : ay;
        }
        y *= 2;
        dcq += ((y << 4) - dcq) >> 10;                  /* the warps can leave a little DC: a 7 Hz high-pass */
        y -= dcq >> 4;
        out[i] += voice_amp(y, m, i) * 2;
    }
    v->ph[0] = ph0;
    v->ph[1] = ph1;
    v->ph[2] = ph2;
    v->s[0] = ic1;
    v->s[1] = ic2;
    v->s[2] = dcq;
}

static const engine_t ENG_WAVET = {
    .name = "WAVET",
    .page_title = {"WAVE", "FILT"},
    .edit = {
        {"TABLE", F_ENUM, 0, 15, 0, N_WAVET_TABLE, 0},
        {"POS", F_PCT, 0, 127, 0, 0, 0},
        {"WARP", F_ENUM, 0, 7, 0, N_WAVET_WARP, 0},
        {"AMT", F_PCT, 0, 127, 0, 0, 0},
        {"CUT", F_CUTOFF, 0, 127, 90, 0, 0},
        {"RES", F_PCT, 0, 127, 20, 0, 0},
        {"DTN", F_INT, 0, 127, 0, 0, 0},
        {"SUB", F_PCT, 0, 127, 0, 0, 0},
    },
    .presets = WAVET_PRESETS,
    .npresets = NELEM(WAVET_PRESETS),
    .note_on = wavet_note_on,
    .render = wavet_render,
    .knob = {P_E1, P_E4, P_E5, P_E3},
    .keep = 0x03,                                       /* the filter survives a retrigger */
};
