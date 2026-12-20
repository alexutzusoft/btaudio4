#ifndef BTA_AUDIO_DSP_H
#define BTA_AUDIO_DSP_H

#include "protocol.h"

#define BTA_RING_SIZE       0x10000U
#define BTA_RING_HDR        16U
#define BTA_RING_DATA_BYTES 0xfff0U
#define BTA_PKT_FRAMES      192U
#define BTA_FRAME_BYTES     8U
#define BTA_PKT_RING_BYTES  (BTA_PKT_FRAMES * BTA_FRAME_BYTES) /* 1536 bytes */
#define BTA_ASRC_HIST       4U
#define BTA_ASRC_MIN_STEP   0.9985
#define BTA_ASRC_MAX_STEP   1.0015
#define BTA_VOL_MAX         150
#define BTA_LIM_CEIL        0.96f
#define BTA_LIM_KNEE_INV    25.0f    /* 1 / (1.0 - 0.96) -> asymptote at 1.0f */
#define BTA_LIM_HOLD_FRAMES 1200     /* 25 ms @ 48 kHz: avoids ripple on low bass */
#define BTA_LIM_REL_COEFF   0.99985f /* ~140 ms release @ 48 kHz */
#define BTA_NIGHT_THRESH    0.10f    /* -20 dBFS */
#define BTA_NIGHT_MAKEUP    1.50f    /* ~+3.5 dB makeup gain */
#define BTA_NIGHT_ATK       0.00208f /* ~10 ms attack @ 48 kHz */
#define BTA_NIGHT_REL       0.000116f /* ~180 ms release @ 48 kHz */

struct bta_biquad {
    float b0, b1, b2, a1, a2;
    float xl1, xl2, yl1, yl2;
    float xr1, xr2, yr1, yr2;
    int active;
};

struct bta_preset_cfg {
    unsigned target_bytes;
    unsigned high_bytes;
    unsigned resync_cap;
    int kern_target;
    int kern_hi;
    int bp_start;
    int bp_floor;
    unsigned long long bp_recover_us;
};

static inline const struct bta_preset_cfg *bta_get_preset_cfg(int preset) {
    static const struct bta_preset_cfg presets[BTA_PRESET_COUNT] = {
        /* 0: Low latency (~20-28 ms total) */
        { 3072U,  7680U, 18432U, 1, 2, 51, 35,  8000000ULL },
        /* 1: Balanced (~30-42 ms total, default) */
        { 4608U, 12288U, 24576U, 1, 3, 51, 32, 10000000ULL },
        /* 2: High stability (~48-64 ms total) */
        { 7680U, 18432U, 36864U, 2, 4, 47, 28, 12000000ULL },
    };
    if (preset < 0 || preset >= BTA_PRESET_COUNT) preset = BTA_PRESET_BALANCED;
    return &presets[preset];
}

struct bta_dsp_state {
    float hist[BTA_ASRC_HIST * 2];
    double phase;
    float err_lpf;
    double integrator;
    double step;
    float cur_gain;
    float lim_env;
    int lim_hold;
    float comp_env;
    struct bta_biquad eq_low;
    struct bta_biquad eq_mid;
    struct bta_biquad eq_high;
    unsigned eq_key;
    unsigned rng;
    int primed;
    int xfade_rem;
    float xfade_tail[BTA_PKT_FRAMES * 2];
};

static inline void bta_bq_clear(struct bta_biquad *q) {
    q->xl1 = q->xl2 = q->yl1 = q->yl2 = 0.0f;
    q->xr1 = q->xr2 = q->yr1 = q->yr2 = 0.0f;
}

static inline void bta_dsp_reset(struct bta_dsp_state *s, float init_gain) {
    for (unsigned i = 0; i < BTA_ASRC_HIST * 2; i++) s->hist[i] = 0.0f;
    for (unsigned i = 0; i < BTA_PKT_FRAMES * 2; i++) s->xfade_tail[i] = 0.0f;
    s->phase = 0.0;
    s->err_lpf = 0.0f;
    s->integrator = 0.0;
    s->step = 1.0;
    s->cur_gain = init_gain;
    s->lim_env = BTA_LIM_CEIL;
    s->lim_hold = 0;
    s->comp_env = 0.0f;
    bta_bq_clear(&s->eq_low);
    bta_bq_clear(&s->eq_mid);
    bta_bq_clear(&s->eq_high);
    s->eq_key = 0xffffffffU;
    if (!s->rng) s->rng = 0x6d2b79f5U;
    s->primed = 0;
    s->xfade_rem = 0;
}

static inline float bta_eq_amp(int db) {
    static const float tbl[29] = {
        0.5011872f,0.5308844f,0.5623413f,0.5956621f,0.6309573f,0.6683439f,0.7079458f,
        0.7498942f,0.7943282f,0.8413951f,0.8912509f,0.9440609f,1.0000000f,1.0592537f,
        1.1220185f,1.1885022f,1.2589254f,1.3335214f,1.4125375f,1.4962357f,1.5848932f,
        1.6788040f,1.7782794f,1.8836491f,1.9952623f,2.1134890f,2.2387211f,2.3713737f,
        2.5118864f
    };
    if (db < -12) db = -12;
    if (db > 16) db = 16;
    return tbl[db + 12];
}

static inline float bta_eq_sqrt_amp(int db) {
    static const float tbl[29] = {
        0.7079458f,0.7286182f,0.7498942f,0.7717915f,0.7943282f,0.8175230f,0.8413951f,
        0.8659643f,0.8912509f,0.9172759f,0.9440609f,0.9716280f,1.0000000f,1.0292005f,
        1.0592537f,1.0901845f,1.1220185f,1.1547820f,1.1885022f,1.2232071f,1.2589254f,
        1.2956867f,1.3335214f,1.3724610f,1.4125375f,1.4537844f,1.4962357f,1.5399265f,
        1.5848932f
    };
    if (db < -12) db = -12;
    if (db > 16) db = 16;
    return tbl[db + 12];
}

/* Fast freestanding sqrt for x in (0, 1] using IEEE-754 initial guess + Newton steps. */
static inline float bta_sqrt01(float x) {
    if (x <= 0.0f) return 0.0f;
    union { float f; unsigned u; } cv;
    cv.f = x;
    cv.u = 0x1fbd1df5U + (cv.u >> 1);
    float g = cv.f;
    g = 0.5f * (g + x / g);
    g = 0.5f * (g + x / g);
    g = 0.5f * (g + x / g);
    return g;
}

static inline void bta_eq_update(struct bta_dsp_state *s, const struct bta_eq_cfg *eq) {
    if (!eq) {
        if (s->eq_key != 0x80000000U) {
            s->eq_low.active = s->eq_mid.active = s->eq_high.active = 0;
            s->eq_key = 0x80000000U;
        }
        return;
    }
    int bass = eq->bass_db + (eq->bass_boost ? 4 : 0);
    if (bass < -12) bass = -12;
    if (bass > 16) bass = 16;
    int mid = eq->mid_db;
    if (mid < BTA_EQ_MIN_DB) mid = BTA_EQ_MIN_DB;
    if (mid > BTA_EQ_MAX_DB) mid = BTA_EQ_MAX_DB;
    int treble = eq->treble_db;
    if (treble < BTA_EQ_MIN_DB) treble = BTA_EQ_MIN_DB;
    if (treble > BTA_EQ_MAX_DB) treble = BTA_EQ_MAX_DB;

    unsigned key = ((unsigned)(bass + 12) & 0x3fU) |
                   (((unsigned)(mid + 12) & 0x3fU) << 6) |
                   (((unsigned)(treble + 12) & 0x3fU) << 12);
    if (key == s->eq_key) return;
    s->eq_key = key;

    /* Low shelf @ 120 Hz, fs = 48000, Q = 0.7071 */
    if (bass == 0) {
        s->eq_low.active = 0;
        bta_bq_clear(&s->eq_low);
    } else {
        const float cw = 0.9998766325f;
        const float alpha = 0.0111067506f;
        float A = bta_eq_amp(bass);
        float sa = bta_eq_sqrt_amp(bass);
        float t = 2.0f * sa * alpha;
        float a0 = (A + 1.0f) + (A - 1.0f) * cw + t;
        float inv = 1.0f / a0;
        s->eq_low.b0 = A * ((A + 1.0f) - (A - 1.0f) * cw + t) * inv;
        s->eq_low.b1 = 2.0f * A * ((A - 1.0f) - (A + 1.0f) * cw) * inv;
        s->eq_low.b2 = A * ((A + 1.0f) - (A - 1.0f) * cw - t) * inv;
        s->eq_low.a1 = -2.0f * ((A - 1.0f) + (A + 1.0f) * cw) * inv;
        s->eq_low.a2 = ((A + 1.0f) + (A - 1.0f) * cw - t) * inv;
        s->eq_low.active = 1;
    }

    /* Peaking EQ @ 1000 Hz, fs = 48000, Q = 1.0 */
    if (mid == 0) {
        s->eq_mid.active = 0;
        bta_bq_clear(&s->eq_mid);
    } else {
        const float cw = 0.9914448614f;
        const float alpha = 0.0652630961f;
        float A = bta_eq_amp(mid);
        float invA = 1.0f / A;
        float a0 = 1.0f + alpha * invA;
        float inv = 1.0f / a0;
        s->eq_mid.b0 = (1.0f + alpha * A) * inv;
        s->eq_mid.b1 = (-2.0f * cw) * inv;
        s->eq_mid.b2 = (1.0f - alpha * A) * inv;
        s->eq_mid.a1 = (-2.0f * cw) * inv;
        s->eq_mid.a2 = (1.0f - alpha * invA) * inv;
        s->eq_mid.active = 1;
    }

    /* High shelf @ 6000 Hz, fs = 48000, Q = 0.7071 */
    if (treble == 0) {
        s->eq_high.active = 0;
        bta_bq_clear(&s->eq_high);
    } else {
        const float cw = 0.7071067812f;
        float A = bta_eq_amp(treble);
        float t = bta_eq_sqrt_amp(treble); /* 2 * sqrt(A) * 0.5 */
        float a0 = (A + 1.0f) - (A - 1.0f) * cw + t;
        float inv = 1.0f / a0;
        s->eq_high.b0 = A * ((A + 1.0f) + (A - 1.0f) * cw + t) * inv;
        s->eq_high.b1 = -2.0f * A * ((A - 1.0f) + (A + 1.0f) * cw) * inv;
        s->eq_high.b2 = A * ((A + 1.0f) + (A - 1.0f) * cw - t) * inv;
        s->eq_high.a1 = 2.0f * ((A - 1.0f) - (A + 1.0f) * cw) * inv;
        s->eq_high.a2 = ((A + 1.0f) - (A - 1.0f) * cw - t) * inv;
        s->eq_high.active = 1;
    }
}

static inline void bta_bq_process_stereo(struct bta_biquad *q, float *l, float *r) {
    float xl = *l, xr = *r;
    float yl = q->b0 * xl + q->b1 * q->xl1 + q->b2 * q->xl2 - q->a1 * q->yl1 - q->a2 * q->yl2;
    float yr = q->b0 * xr + q->b1 * q->xr1 + q->b2 * q->xr2 - q->a1 * q->yr1 - q->a2 * q->yr2;
    q->xl2 = q->xl1; q->xl1 = xl; q->yl2 = q->yl1; q->yl1 = yl;
    q->xr2 = q->xr1; q->xr1 = xr; q->yr2 = q->yr1; q->yr1 = yr;
    *l = yl;
    *r = yr;
}

static inline void bta_dsp_night_mode(struct bta_dsp_state *s, float *l, float *r) {
    float al = *l >= 0.0f ? *l : -*l;
    float ar = *r >= 0.0f ? *r : -*r;
    float p = al > ar ? al : ar;
    float env = s->comp_env;
    float coeff = p > env ? BTA_NIGHT_ATK : BTA_NIGHT_REL;
    env += coeff * (p - env);
    s->comp_env = env;
    float g = BTA_NIGHT_MAKEUP;
    if (env > BTA_NIGHT_THRESH) {
        float ratio = BTA_NIGHT_THRESH / env; /* (0, 1] */
        float sr = bta_sqrt01(ratio);
        float qrt = bta_sqrt01(sr);
        g *= sr * qrt; /* ratio ^ 0.75 => 4:1 compression */
    }
    *l *= g;
    *r *= g;
}

static inline float bta_target_gain(int volume, int volume_synced) {
    if (volume <= 0) return 0.0f;
    if (volume > 100) {
        if (volume > BTA_VOL_MAX) volume = BTA_VOL_MAX;
        float v = (float)volume * 0.01f;
        return v * v;
    }
    if (volume == 100) return 1.0f;
    if (volume_synced) return 1.0f;
    float v = (float)volume * 0.01f;
    return v * v;
}

/* C1-continuous soft-clip safety ceiling: identity for |x| <= 0.96,
 * smooth rational saturation asymptotically approaching +/-1.0. */
static inline float bta_soft_clip(float x) {
    float ax = x >= 0.0f ? x : -x;
    if (ax <= BTA_LIM_CEIL) return x;
    float d = ax - BTA_LIM_CEIL;
    float y = BTA_LIM_CEIL + d / (1.0f + d * BTA_LIM_KNEE_INV);
    return x >= 0.0f ? y : -y;
}

/* Linked stereo peak limiter with 25 ms hold + smooth release, followed by
 * the C1 soft-clip safety ceiling. Used only when gain > 1.0 or releasing. */
static inline void bta_dsp_limit_stereo(struct bta_dsp_state *s, float *l, float *r) {
    float al = *l >= 0.0f ? *l : -*l;
    float ar = *r >= 0.0f ? *r : -*r;
    float p = al > ar ? al : ar;
    float env = s->lim_env;
    if (p > env) {
        env = p;
        s->lim_hold = BTA_LIM_HOLD_FRAMES;
    } else if (s->lim_hold > 0) {
        s->lim_hold--;
    } else {
        env *= BTA_LIM_REL_COEFF;
    }
    if (env > BTA_LIM_CEIL) {
        float lg = BTA_LIM_CEIL / env;
        *l *= lg;
        *r *= lg;
        s->lim_env = env;
    } else {
        s->lim_env = BTA_LIM_CEIL;
        s->lim_hold = 0;
    }
    *l = bta_soft_clip(*l);
    *r = bta_soft_clip(*r);
}

static inline unsigned bta_ring_avail(unsigned writepos, unsigned readpos) {
    return (writepos >= readpos) ? (writepos - readpos) : (BTA_RING_DATA_BYTES - readpos + writepos);
}

static inline unsigned bta_ring_advance(unsigned cursor, unsigned bytes) {
    unsigned off = (cursor - BTA_RING_HDR + bytes) % BTA_RING_DATA_BYTES;
    return BTA_RING_HDR + off;
}

static inline unsigned bta_ring_back(unsigned writepos, unsigned bytes) {
    unsigned off = writepos - BTA_RING_HDR;
    off = (off >= bytes) ? (off - bytes) : (off + BTA_RING_DATA_BYTES - bytes);
    return BTA_RING_HDR + off;
}

static inline unsigned bta_ring_read_bytes(const unsigned char *ring, unsigned cursor,
                                           void *dst, unsigned bytes,
                                           void *(*copy_fn)(void *, const void *, unsigned long)) {
    unsigned first = BTA_RING_SIZE - cursor;
    if (first >= bytes) {
        copy_fn(dst, ring + cursor, bytes);
        cursor += bytes;
        if (cursor == BTA_RING_SIZE) cursor = BTA_RING_HDR;
        return cursor;
    }
    copy_fn(dst, ring + cursor, first);
    copy_fn((unsigned char *)dst + first, ring + BTA_RING_HDR, bytes - first);
    return BTA_RING_HDR + (bytes - first);
}

/* 4-point Catmull-Rom cubic Hermite interpolation at t in [0, 1). */
static inline float bta_hermite4(float y0, float y1, float y2, float y3, float t) {
    float c0 = y1;
    float c1 = 0.5f * (y2 - y0);
    float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + c0;
}

static inline void bta_asrc_update(struct bta_dsp_state *s, unsigned avail_after_bytes,
                                   const struct bta_preset_cfg *cfg, int kern_err_pkts) {
    /* Include kernel queue error (each A2DP packet ~ 8 ms = 3072 ring bytes) as gentle nudge. */
    float target = (float)cfg->target_bytes;
    float eff_avail = (float)avail_after_bytes + (float)kern_err_pkts * 1024.0f;
    float err_frames = (eff_avail - target) * 0.125f;
    s->err_lpf += 0.05f * (err_frames - s->err_lpf);
    s->integrator += (double)s->err_lpf * 2.5e-8;
    if (s->integrator > 0.0012) s->integrator = 0.0012;
    if (s->integrator < -0.0012) s->integrator = -0.0012;
    double step = 1.0 + (double)s->err_lpf * 1.8e-5 + s->integrator;
    if (step > BTA_ASRC_MAX_STEP) step = BTA_ASRC_MAX_STEP;
    if (step < BTA_ASRC_MIN_STEP) step = BTA_ASRC_MIN_STEP;
    s->step = step;
}

static inline unsigned bta_rng_next(struct bta_dsp_state *s) {
    unsigned x = s->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s->rng = x ? x : 0x6d2b79f5U;
    return s->rng;
}

/* Prime 4 stereo history frames from the ring before resampling begins. */
static inline unsigned bta_dsp_prime(struct bta_dsp_state *s, const unsigned char *ring,
                                     unsigned cursor,
                                     void *(*copy_fn)(void *, const void *, unsigned long)) {
    cursor = bta_ring_read_bytes(ring, cursor, s->hist, BTA_ASRC_HIST * BTA_FRAME_BYTES, copy_fn);
    for (unsigned i = 0; i < BTA_ASRC_HIST * 2; i++) {
        float f = s->hist[i];
        if (f != f) f = 0.0f;
        else if (f > 1.0f) f = 1.0f;
        else if (f < -1.0f) f = -1.0f;
        s->hist[i] = f;
    }
    s->phase = 0.0;
    s->primed = 1;
    return cursor;
}

/* Capture pre-jump tail for a click-free 192-frame crossfade across an overflow resync. */
static inline void bta_dsp_capture_xfade(struct bta_dsp_state *s, const unsigned char *ring,
                                         unsigned cursor,
                                         void *(*copy_fn)(void *, const void *, unsigned long)) {
    bta_ring_read_bytes(ring, cursor, s->xfade_tail, BTA_PKT_RING_BYTES, copy_fn);
    for (unsigned i = 0; i < BTA_PKT_FRAMES * 2; i++) {
        float f = s->xfade_tail[i];
        if (f != f) f = 0.0f;
        else if (f > 1.0f) f = 1.0f;
        else if (f < -1.0f) f = -1.0f;
        s->xfade_tail[i] = f;
    }
    s->xfade_rem = (int)BTA_PKT_FRAMES;
}

/* Consume input frames from ring, resample 192 stereo frames, apply optional
 * mono / 3-band EQ + bass boost / night mode / balance, ramped perceptual gain,
 * overflow crossfade, peak limiter, TPDF dither + symmetric round-to-int16. */
static inline unsigned bta_dsp_process(struct bta_dsp_state *s, const unsigned char *ring,
                                       unsigned cursor, float target_gain,
                                       const struct bta_eq_cfg *eq, short out_pcm[384],
                                       unsigned *peak_out, unsigned *nan_out, unsigned *clip_out,
                                       void *(*copy_fn)(void *, const void *, unsigned long)) {
    double step = s->step;
    double end_pos = s->phase + (double)BTA_PKT_FRAMES * step;
    unsigned consume = (unsigned)end_pos;
    if (consume < 190U) consume = 190U;
    if (consume > 194U) consume = 194U;

    bta_eq_update(s, eq);
    int eq_mono = eq && eq->mono;
    int eq_night = eq && eq->night_mode;
    int eq_bal = eq ? eq->balance : 0;
    if (eq_bal < BTA_BAL_MIN) eq_bal = BTA_BAL_MIN;
    if (eq_bal > BTA_BAL_MAX) eq_bal = BTA_BAL_MAX;
    float bal_l = eq_bal > 0 ? (1.0f - (float)eq_bal * 0.01f) : 1.0f;
    float bal_r = eq_bal < 0 ? (1.0f + (float)eq_bal * 0.01f) : 1.0f;
    int eq_low_on = s->eq_low.active;
    int eq_mid_on = s->eq_mid.active;
    int eq_high_on = s->eq_high.active;
    int may_boost = eq_low_on || eq_mid_on || eq_high_on || eq_night;
    if (!eq_night) s->comp_env = 0.0f;

    float buf[(BTA_ASRC_HIST + 196U) * 2];
    for (unsigned i = 0; i < BTA_ASRC_HIST * 2; i++) buf[i] = s->hist[i];
    cursor = bta_ring_read_bytes(ring, cursor, buf + BTA_ASRC_HIST * 2, consume * BTA_FRAME_BYTES, copy_fn);

    unsigned nans = 0, clips = 0;
    unsigned total_in = BTA_ASRC_HIST + consume;
    for (unsigned i = BTA_ASRC_HIST * 2; i < total_in * 2; i++) {
        float f = buf[i];
        if (f != f) { f = 0.0f; nans++; }
        else if (f > 1.0f) { f = 1.0f; clips++; }
        else if (f < -1.0f) { f = -1.0f; clips++; }
        buf[i] = f;
    }

    int bypass = (s->phase == 0.0 && step > 0.99999 && step < 1.00001);
    float gain = s->cur_gain;
    float dgain = (target_gain - gain) * (1.0f / (float)BTA_PKT_FRAMES);
    unsigned peak = 0;
    int do_xfade = (s->xfade_rem > 0);

    for (unsigned k = 0; k < BTA_PKT_FRAMES; k++) {
        float fl, fr;
        if (bypass) {
            unsigned base = (1U + k) * 2U;
            fl = buf[base];
            fr = buf[base + 1U];
        } else {
            double pos = s->phase + (double)k * step;
            unsigned idx = (unsigned)pos;
            if (idx >= consume) idx = consume - 1U;
            float t = (float)(pos - (double)idx);
            unsigned i0 = idx * 2U;
            unsigned i1 = (idx + 1U) * 2U;
            unsigned i2 = (idx + 2U) * 2U;
            unsigned i3 = (idx + 3U) * 2U;
            fl = bta_hermite4(buf[i0], buf[i1], buf[i2], buf[i3], t);
            fr = bta_hermite4(buf[i0 + 1U], buf[i1 + 1U], buf[i2 + 1U], buf[i3 + 1U], t);
        }

        if (do_xfade) {
            float w = (float)k * (1.0f / (float)BTA_PKT_FRAMES);
            float iw = 1.0f - w;
            fl = s->xfade_tail[k * 2U] * iw + fl * w;
            fr = s->xfade_tail[k * 2U + 1U] * iw + fr * w;
        }

        if (eq_mono) {
            float m = 0.5f * (fl + fr);
            fl = m;
            fr = m;
        }
        if (eq_low_on) bta_bq_process_stereo(&s->eq_low, &fl, &fr);
        if (eq_mid_on) bta_bq_process_stereo(&s->eq_mid, &fl, &fr);
        if (eq_high_on) bta_bq_process_stereo(&s->eq_high, &fl, &fr);
        if (eq_night) bta_dsp_night_mode(s, &fl, &fr);
        if (eq_bal) {
            fl *= bal_l;
            fr *= bal_r;
        }

        gain += dgain;

        unsigned r_a = bta_rng_next(s);
        unsigned r_b = bta_rng_next(s);
        float d_l = (float)((int)(r_a & 0xffffU) + (int)(r_a >> 16) - 65536) * (1.0f / 65536.0f);
        float d_r = (float)((int)(r_b & 0xffffU) + (int)(r_b >> 16) - 65536) * (1.0f / 65536.0f);

        float sl, sr;
        if (may_boost || gain > 1.00001f || s->lim_env > BTA_LIM_CEIL) {
            sl = fl * gain;
            sr = fr * gain;
            bta_dsp_limit_stereo(s, &sl, &sr);
            sl = sl * 32767.0f + d_l;
            sr = sr * 32767.0f + d_r;
        } else {
            float scale = gain * 32767.0f;
            sl = fl * scale + d_l;
            sr = fr * scale + d_r;
        }
        int il = (int)(sl >= 0.0f ? (sl + 0.5f) : (sl - 0.5f));
        int ir = (int)(sr >= 0.0f ? (sr + 0.5f) : (sr - 0.5f));
        if (il > 32767) il = 32767; else if (il < -32767) il = -32767;
        if (ir > 32767) ir = 32767; else if (ir < -32767) ir = -32767;

        out_pcm[k * 2U] = (short)il;
        out_pcm[k * 2U + 1U] = (short)ir;
        unsigned al = (unsigned)(il < 0 ? -il : il);
        unsigned ar = (unsigned)(ir < 0 ? -ir : ir);
        if (al > peak) peak = al;
        if (ar > peak) peak = ar;
    }

    s->cur_gain = target_gain;
    if (do_xfade) s->xfade_rem = 0;

    for (unsigned i = 0; i < BTA_ASRC_HIST * 2; i++) {
        s->hist[i] = buf[consume * 2U + i];
    }
    s->phase = bypass ? 0.0 : (end_pos - (double)consume);
    if (s->phase < 0.0) s->phase = 0.0;
    if (s->phase >= 1.0) s->phase -= (double)(int)s->phase;

    *peak_out = peak;
    *nan_out = nans;
    *clip_out = clips;
    return cursor;
}

#endif
