/**
 * @file beat.c
 * @brief Causal multi-band flux + comb/PLL beat tracker.
 *
 * Design (stage 1b, owner-approved): three F32 biquad bands replace the
 * STFT path deliberately. Each band is half-wave rectified and envelope
 * followed; the positive envelope jump at each analysis hop is that band's
 * flux, and the three fluxes sum into one novelty scalar. A comb over the
 * novelty ring proposes a period in 60..180 BPM, a slow integrator follows
 * it, and a phase accumulator emits one event per beat boundary.
 *
 * Why bands instead of an RFFT plan: the RFFT plan is heap-created and has
 * no lifecycle entry point in this API, so a caller-owned instance would
 * either leak a plan per init or need a second destroy call. Three biquads
 * live entirely inside the instance: zero allocation at ANY point, no plan
 * lifetime, ~6.4 KiB of state instead of ~20 KiB of plan + buffers, and the
 * same F32 / -ffp-contract=off determinism as the rest of the library.
 * Nothing here uses stdio, locks or a clock.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"

#include <string.h>

/* 1536 hops = 4.096 s at the default 48 kHz / 128-frame hop. The comb
 * compares at most COMB_WINDOW hops against lags up to lag_max, so the two
 * must sum to RING_HOPS. */
#define BEAT_RING_HOPS      1536u
#define BEAT_COMB_WINDOW    1152u
#define BEAT_COMB_INTERVAL  48u   /* re-score ~8 times/s at the default hop */
#define BEAT_EVENT_SLOTS    8u

/* Band centres at 48 kHz (Hz) and their novelty weights. Broadband clicks
 * excite all three; a kick leans on the low band, a hat on the high band. */
static const float k_band_hz[3] = { 250.0f, 1500.0f, 5000.0f };
static const float k_band_q[3]  = { 1.0f, 1.0f, 1.0f };
static const float k_band_w[3]  = { 1.0f, 0.9f, 0.75f };

typedef struct {
    float b0, b1, b2, a1, a2;  /* TDF2 coefficients (from biquad_design) */
    float z1, z2;              /* TDF2 state, mono */
} beat_band_t;

typedef struct noctilio_beat_state {
    uint32_t sample_rate;
    uint32_t frame_hop;
    float    hop_rate;         /* sample_rate / frame_hop */
    uint16_t lag_min;          /* 180 BPM, in hops */
    uint16_t lag_max;          /*  60 BPM, in hops */
    uint16_t comb_window;
    float    attack;           /* one-pole envelope coefficients, derived
                                * from tau with a pure-rational approximation
                                * so push() calls no libm at all */
    float    release;
    float    novelty_mean;
    float    novelty[BEAT_RING_HOPS];
    uint16_t ring_pos;
    uint16_t partial;          /* frames held toward the next hop */
    uint32_t hops;             /* completed hops since init */

    beat_band_t band[3];
    float       env[3];
    float       prev_env[3];

    uint16_t comb_countdown;
    float    period;           /* hops per beat; 0 while unlocked */
    float    phase;            /* 0..1 */
    float    bpm;
    float    confidence;
    bool     locked;
    uint8_t  consistency;      /* consecutive onsets inside the period gate */
    uint8_t  octave_votes;
    uint32_t last_onset;
    uint64_t frames_consumed;
    uint64_t last_beat_frame;

    /* Bounded one-shot event FIFO; overflow overwrites the oldest event. */
    uint64_t ev_frame[BEAT_EVENT_SLOTS];
    float    ev_bpm[BEAT_EVENT_SLOTS];
    float    ev_phase[BEAT_EVENT_SLOTS];
    float    ev_conf[BEAT_EVENT_SLOTS];
    uint8_t  ev_head;
    uint8_t  ev_count;
} noctilio_beat_state_t;

_Static_assert(sizeof(noctilio_beat_state_t) <= NOCTILIO_BEAT_INSTANCE_BYTES,
               "beat state outgrows NOCTILIO_BEAT_INSTANCE_BYTES");
_Static_assert(_Alignof(noctilio_beat_state_t) <= _Alignof(noctilio_beat_instance_t),
               "beat instance union cannot align its private state");

static noctilio_beat_state_t *state_of(noctilio_beat_instance_t *inst) {
    return (noctilio_beat_state_t *)(void *)inst->bytes;
}

static const noctilio_beat_state_t *const_state_of(const noctilio_beat_instance_t *inst) {
    return (const noctilio_beat_state_t *)(const void *)inst->bytes;
}

/* ── lifecycle ────────────────────────────────────────────────────────── */

size_t noctilio_beat_state_bytes(void) {
    return (size_t)NOCTILIO_BEAT_INSTANCE_BYTES;
}

noctilio_err_t noctilio_beat_init(noctilio_beat_instance_t *instance,
                                  uint32_t sample_rate, uint32_t frame_hop) {
    if (!instance || sample_rate == 0u || frame_hop == 0u)
        return NOCTILIO_ERR_PARAM;

    const float hop_rate = (float)sample_rate / (float)frame_hop;
    /* lag_max = hop_rate (60 BPM) must leave room for a window of at
     * least twice that lag inside the fixed ring. */
    if (hop_rate < 4.0f || hop_rate > (float)NOCTILIO_BEAT_MAX_HOP_RATE)
        return NOCTILIO_ERR_PARAM;

    memset(instance->bytes, 0, sizeof instance->bytes);
    noctilio_beat_state_t *s = state_of(instance);
    s->sample_rate = sample_rate;
    s->frame_hop = frame_hop;
    s->hop_rate = hop_rate;
    s->lag_min = (uint16_t)(hop_rate / 3.0f + 0.5f); /* 180 BPM */
    s->lag_max = (uint16_t)(hop_rate + 0.5f);        /*  60 BPM */
    if (s->lag_min < 4u)
        s->lag_min = 4u;
    s->comb_window = (uint16_t)(BEAT_RING_HOPS - s->lag_max);
    if (s->comb_window > BEAT_COMB_WINDOW)
        s->comb_window = BEAT_COMB_WINDOW;

    /* k = 1/(1 + sr*tau): the first-order rational form of
     * 1 - exp(-1/(sr*tau)), rounded identically on every target. */
    s->attack  = 1.0f / (1.0f + 0.002f * (float)sample_rate);  /* ~2 ms */
    s->release = 1.0f / (1.0f + 0.030f * (float)sample_rate);  /* ~30 ms */

    for (uint32_t b = 0u; b < 3u; b++) {
        noctilio_biquad_t d;
        noctilio_biquad_design(&d, (uint8_t)NOCTILIO_BIQUAD_BPF,
                               k_band_hz[b], k_band_q[b], 0.0f,
                               (float)sample_rate);
        s->band[b].b0 = d.b0;
        s->band[b].b1 = d.b1;
        s->band[b].b2 = d.b2;
        s->band[b].a1 = d.a1;
        s->band[b].a2 = d.a2;
    }
    return NOCTILIO_OK;
}

void noctilio_beat_reset(noctilio_beat_instance_t *instance) {
    if (!instance)
        return;
    uint32_t sr = state_of(instance)->sample_rate;
    uint32_t hop = state_of(instance)->frame_hop;
    if (sr == 0u || hop == 0u)
        return;
    (void)noctilio_beat_init(instance, sr, hop);
}

/* ── novelty ──────────────────────────────────────────────────────────── */

static float band_tick(beat_band_t *f, float x) {
    float y = f->b0 * x + f->z1;
    f->z1 = f->b1 * x - f->a1 * y + f->z2;
    f->z2 = f->b2 * x - f->a2 * y;
    /* Same denormal defence as src/dsp/filter.c: a silent tail must not
     * stall the FPU, and -600 dBFS cannot colour audible analysis. */
    if (f->z1 > -1e-30f && f->z1 < 1e-30f)
        f->z1 = 0.0f;
    if (f->z2 > -1e-30f && f->z2 < 1e-30f)
        f->z2 = 0.0f;
    return y;
}

static void push_event(noctilio_beat_state_t *s, uint64_t frame, float phase) {
    uint8_t idx = s->ev_head;
    if (s->ev_count == BEAT_EVENT_SLOTS)
        s->ev_head = (uint8_t)((s->ev_head + 1u) % BEAT_EVENT_SLOTS);
    else
        s->ev_count++;
    s->ev_frame[idx] = frame;
    s->last_beat_frame = frame;
    s->ev_bpm[idx] = s->bpm;
    s->ev_phase[idx] = phase;
    s->ev_conf[idx] = s->confidence;
}

/** Emit every boundary crossed by a phase increment. */
static void advance_phase(noctilio_beat_state_t *s) {
    if (!s->locked || s->period <= 0.0f)
        return;
    s->phase += 1.0f / s->period;
    for (uint32_t guard = 0u; guard < 4u && s->phase >= 1.0f; guard++) {
        s->phase -= 1.0f;
        uint64_t frame = (uint64_t)s->hops * (uint64_t)s->frame_hop;
        uint32_t back = (uint32_t)(s->phase * (float)s->frame_hop);
        if (back > frame)
            back = 0u;
        push_event(s, frame - (uint64_t)back, s->phase);
    }
}

/* ── comb / tempo stage ───────────────────────────────────────────────── */

typedef struct {
    float    lag;    /* sub-hop-period estimate, 0 when nothing found */
    float    score;  /* best raw cross-sum */
    float    here;   /* score at the integer lag nearest the current period */
} comb_result_t;

/** Raw novelty cross-sum at one integer lag (no allocation). */
static float score_at(const noctilio_beat_state_t *s, uint16_t lag) {
    uint16_t ia = (uint16_t)((s->ring_pos + BEAT_RING_HOPS - 1u) % BEAT_RING_HOPS);
    float sum = 0.0f;
    for (uint16_t i = 0u; i < s->comb_window; i++) {
        uint16_t ib = (ia >= lag) ? (uint16_t)(ia - lag)
                                  : (uint16_t)(ia + BEAT_RING_HOPS - lag);
        sum += s->novelty[ia] * s->novelty[ib];
        if (ia == 0u)
            ia = BEAT_RING_HOPS;
        ia--;
    }
    return sum;
}

static comb_result_t comb_score(const noctilio_beat_state_t *s) {
    comb_result_t r = { 0.0f, 0.0f, 0.0f };
    if (s->hops < (uint32_t)s->lag_max * 3u)
        return r;

    uint16_t best_lag = 0u;
    float best = 0.0f;
    for (uint16_t lag = s->lag_min; lag <= s->lag_max; lag++) {
        float sum = score_at(s, lag);
        if (lag == (uint16_t)(s->period + 0.5f))
            r.here = sum;
        if (best_lag == 0u || sum > best) {
            best = sum;
            best_lag = lag;
        }
    }
    if (best_lag == 0u || best < 2.0f)
        return r;

    /* An odd-half-beat period (e.g. 187.5 hops at 120 BPM) alternates
     * 187/188-hop gaps, so the exact two-beat lag can outscore the true
     * one-beat lag. Prefer a sub-multiple when it scores at least 55% as
     * highly: that removes the half-time octave error without ever
     * inventing a faster beat where no novelty supports one. */
    for (uint16_t div = 2u; div <= 3u; div++) {
        uint16_t cand = (uint16_t)(best_lag / div);
        if (cand < s->lag_min)
            continue;
        float sc = score_at(s, cand);
        if (sc >= 0.55f * best) {
            best_lag = cand;
            best = sc;
            break;
        }
    }

    /* Parabolic interpolation over three integer lags recovers a
     * fractional hop period instead of quantising to whole hops. */
    float sm1 = score_at(s, (uint16_t)(best_lag - 1u));
    float s0 = best;
    float sp1 = (best_lag < s->lag_max) ? score_at(s, (uint16_t)(best_lag + 1u)) : 0.0f;
    float lag = (float)best_lag;
    float denom = sm1 - 2.0f * s0 + sp1;
    if (denom < -1e-9f || denom > 1e-9f) {
        float delta = 0.5f * (sm1 - sp1) / denom;
        if (delta > -0.5f && delta < 0.5f)
            lag += delta;
    }
    r.lag = lag;
    r.score = best;
    return r;
}

static void comb_update(noctilio_beat_state_t *s) {
    comb_result_t r = comb_score(s);
    if (r.lag <= 0.0f)
        return;

    if (!s->locked) {
        s->period = r.lag;
        s->phase = 0.0f;
        /* Seed phase from the strongest recent novelty peak so the first
         * emitted beat lands on a click rather than an arbitrary offset. */
        uint16_t peak_ago = 0u;
        float peak = 0.0f;
        bool have_peak = false;
        uint16_t ia = (uint16_t)((s->ring_pos + BEAT_RING_HOPS - 1u) % BEAT_RING_HOPS);
        for (uint16_t i = 0u; i < s->lag_max; i++) {
            if (s->novelty[ia] > peak) {
                peak = s->novelty[ia];
                peak_ago = i;
                have_peak = true;
            }
            if (ia == 0u)
                ia = BEAT_RING_HOPS;
            ia--;
        }
        if (have_peak && peak >= 1.0f) {
            float cycles = ((float)peak_ago + 1.0f) / s->period;
            s->phase = cycles - (float)(uint32_t)cycles;
            /* Anchor the onset clock at the actual peak hop, not at the
             * eval hop — otherwise the first onset interval is short by
             * up to a whole period and drags the integrator off tempo. */
            s->last_onset = (float)(s->hops - 1u - peak_ago);
        } else {
            s->last_onset = (float)s->hops;
        }
        s->locked = true;
        s->bpm = 60.0f * s->hop_rate / s->period;
        s->confidence = 0.25f;
        s->consistency = 0u;
        s->octave_votes = 0u;
        return;
    }

    const float ratio = r.lag / s->period;
    if (ratio > 1.75f || ratio < 0.6f) {
        /* Octave / half-time hysteresis: a competing period must win by
         * 40% in raw comb score on THREE consecutive evaluations. */
        if (r.score > r.here * 1.4f) {
            if (++s->octave_votes >= 3u) {
                s->period = r.lag;
                s->consistency = 0u;
                s->octave_votes = 0u;
                s->confidence = 0.25f;
            }
        } else {
            s->octave_votes = 0u;
        }
    } else if (ratio > 0.85f && ratio < 1.15f) {
        /* Once four onsets agree, their integer hop intervals are the
         * finer clock: a 187.5-hop beat alternates 187/188-hop gaps and
         * a comb peak quantised to hops would bias the tempo low. Only
         * an unlocked/partially locked tracker takes a comb correction. */
        if (s->consistency < 4u)
            s->period += 0.015f * (r.lag - s->period);
        s->octave_votes = 0u;
    }
    s->bpm = 60.0f * s->hop_rate / s->period;
}

/* ── hop boundary ─────────────────────────────────────────────────────── */

static void finish_hop(noctilio_beat_state_t *s) {
    float nov = 0.0f;
    for (uint32_t b = 0u; b < 3u; b++) {
        float d = s->env[b] - s->prev_env[b];
        if (d > 0.0f)
            nov += k_band_w[b] * d;
        s->prev_env[b] = s->env[b];
    }

    s->novelty_mean += (nov - s->novelty_mean)
                     * (1.0f / (1.0f + 1.5f * s->hop_rate));
    float norm = nov / (s->novelty_mean + 1e-6f);
    if (norm > 2.0f)
        norm = 2.0f;
    s->novelty[s->ring_pos] = norm;
    s->ring_pos = (uint16_t)((s->ring_pos + 1u) % BEAT_RING_HOPS);
    s->hops++;

    if (s->locked && s->period > 0.0f) {
        uint32_t since = s->hops - s->last_onset;
        float refractory = 0.45f * s->period;
        if (refractory < 8.0f)
            refractory = 8.0f;
        if (norm >= 1.0f && (float)since >= refractory) {
            float d = (float)since;
            float lo = 0.80f * s->period;
            float hi = 1.20f * s->period;
            if (d >= lo && d <= hi) {
                /* Onset-driven PLL correction: integer hop intervals are
                 * the fine clock; the comb supplies the coarse period.
                 * Acquire fast on the first four intervals, then settle. */
                float g = (s->consistency < 4u) ? 0.50f : 0.10f;
                s->period += g * (d - s->period);
                if (s->consistency < 4u)
                    s->consistency++;
                s->confidence = 0.25f + 0.1875f * (float)s->consistency;
                float err = (s->phase > 0.5f) ? (s->phase - 1.0f) : s->phase;
                if (err > -0.3f && err < 0.3f) {
                    s->phase -= 0.35f * err;
                    if (s->phase < 0.0f)
                        s->phase += 1.0f;
                }
                s->last_onset = s->hops;
            } else if (d > 1.35f * s->period && d < 2.6f * s->period) {
                /* One beat was missed: re-anchor, lose confidence, but do
                 * not invent a new tempo from a doubled interval. */
                s->last_onset = s->hops;
                s->consistency = 0u;
                s->confidence = 0.25f;
            }
            /* Anything closer than 0.8 periods is an offbeat or accent.
             * It must NOT re-anchor the tracker: syncopation would then
             * halve the measured interval forever. */
        }
        if ((float)(s->hops - s->last_onset) > 2.5f * s->period) {
            s->confidence *= 0.99f;
            if ((float)(s->hops - s->last_onset) > 8.0f * s->period) {
                s->locked = false;
                s->period = 0.0f;
                s->bpm = 0.0f;
                s->confidence = 0.0f;
                s->phase = 0.0f;
                s->consistency = 0u;
                s->octave_votes = 0u;
            }
        }
        s->bpm = 60.0f * s->hop_rate / s->period;
    }

    advance_phase(s);

    if (++s->comb_countdown >= BEAT_COMB_INTERVAL) {
        s->comb_countdown = 0u;
        comb_update(s);
    }
}

/* ── public streaming API ─────────────────────────────────────────────── */

void noctilio_beat_push(noctilio_beat_instance_t *instance,
                        const noctilio_stereo_f32_t *pcm, uint32_t frames) {
    if (!instance || !pcm)
        return;
    noctilio_beat_state_t *s = state_of(instance);
    if (s->frame_hop == 0u)
        return;

    for (uint32_t i = 0u; i < frames; i++) {
        float mono = 0.5f * (pcm[i].left + pcm[i].right);
        for (uint32_t b = 0u; b < 3u; b++) {
            float y = band_tick(&s->band[b], mono);
            float rect = (y > 0.0f) ? y : 0.0f;
            float k = (rect > s->env[b]) ? s->attack : s->release;
            s->env[b] += (rect - s->env[b]) * k;
        }
        s->frames_consumed++;
        if (++s->partial >= s->frame_hop) {
            s->partial = 0u;
            finish_hop(s);
        }
    }
}

bool noctilio_beat_poll(noctilio_beat_instance_t *instance, noctilio_beat_t *out) {
    if (!instance || !out)
        return false;
    noctilio_beat_state_t *s = state_of(instance);
    if (s->ev_count == 0u)
        return false;
    uint8_t idx = s->ev_head;
    out->bpm = s->ev_bpm[idx];
    out->phase = s->ev_phase[idx];
    out->confidence = s->ev_conf[idx];
    out->beat_frame = s->ev_frame[idx];
    s->ev_head = (uint8_t)((s->ev_head + 1u) % BEAT_EVENT_SLOTS);
    s->ev_count--;
    return true;
}

void noctilio_beat_state(const noctilio_beat_instance_t *instance,
                         noctilio_beat_t *out) {
    if (!instance || !out)
        return;
    const noctilio_beat_state_t *s = const_state_of(instance);
    out->bpm = s->bpm;
    out->phase = s->phase;
    out->confidence = s->confidence;
    out->beat_frame = s->last_beat_frame;
}
