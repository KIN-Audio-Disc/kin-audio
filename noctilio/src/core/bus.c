/**
 * @file bus.c
 * @brief Noctilio master bus — EQ, limiter, and bus-level FX.
 *
 * Runs as part of the mixer's per-buffer processing cycle.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio_internal.h"
#include <math.h>
#include <string.h>

/* ── Output metering (audit P3/P4) ──────────────────────────────────────
 *
 * Running sums over the post-bus output, accumulated in
 * noctilio_bus_process below. Double-precision sums (metering precision;
 * the signal path stays F32): a float sum of squares over a long window
 * would quantise once the sum passes 2^13, while these three doubles
 * cost one emulated add each on M55 — still negligible next to the EQ
 * cascade in the same pass. */

static struct {
    double s_lr;      /* sum(L*R) — the correlation numerator */
    double s_ll;      /* sum(L^2) */
    double s_rr;      /* sum(R^2) */
    float peak_l;     /* max |L| since reset */
    float peak_r;     /* max |R| since reset */
    uint64_t frames;  /* frames accumulated since reset */
} g_meter;

void noctilio_bus_meter_reset(void) {
    memset(&g_meter, 0, sizeof(g_meter));
}

noctilio_err_t noctilio_bus_correlation(float *out) {
    double den;
    double c;
    if (!out)
        return NOCTILIO_ERR_PARAM;
    if (g_meter.frames == 0)
        return NOCTILIO_ERR_NOT_FOUND;
    den = sqrt(g_meter.s_ll * g_meter.s_rr);
    if (den <= 0.0) {
        /* One or both channels silent: the coefficient is 0/0. */
        *out = 0.0f;
        return NOCTILIO_OK;
    }
    c = g_meter.s_lr / den;
    *out = noc_clampf((float)c, -1.0f, 1.0f);
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_bus_levels(float *rms_db_l, float *rms_db_r,
                                   float *peak_l, float *peak_r) {
    if (!rms_db_l || !rms_db_r || !peak_l || !peak_r)
        return NOCTILIO_ERR_PARAM;
    if (g_meter.frames == 0)
        return NOCTILIO_ERR_NOT_FOUND;
    /* RMS dBFS = 10*log10(mean square). Silence reads -INFINITY. */
    *rms_db_l = (g_meter.s_ll > 0.0)
                    ? 10.0f * log10f((float)(g_meter.s_ll / (double)g_meter.frames))
                    : -INFINITY;
    *rms_db_r = (g_meter.s_rr > 0.0)
                    ? 10.0f * log10f((float)(g_meter.s_rr / (double)g_meter.frames))
                    : -INFINITY;
    *peak_l = g_meter.peak_l;
    *peak_r = g_meter.peak_r;
    return NOCTILIO_OK;
}

/* ── EQ presets ───────────────────────────────────────────────────────── */

typedef struct {
    float freq;
    float gain_db;
    float q;
} eq_band_preset_t;

static const eq_band_preset_t g_eq_presets[][NOCTILIO_MAX_EQ_BANDS] = {
    /* 0: FLAT — all bands inactive */
    {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}},

    /* 1: WARM — bass boost, slight treble cut */
    {
        {100.0f, 4.0f, 0.7f},
        {250.0f, 2.0f, 0.8f},
        {1000.0f, 0.0f, 1.0f},
        {3000.0f, -1.0f, 0.8f},
        {8000.0f, -2.0f, 0.7f},
        {16000.0f, -3.0f, 0.7f},
    },

    /* 2: BRIGHT — treble boost, slight bass cut */
    {
        {80.0f, -2.0f, 0.7f},
        {250.0f, -1.0f, 0.8f},
        {1000.0f, 0.0f, 1.0f},
        {3000.0f, 2.0f, 0.8f},
        {8000.0f, 4.0f, 0.7f},
        {16000.0f, 3.0f, 0.7f},
    },

    /* 3: V-CURVE — bass + treble boost, mid cut */
    {
        {80.0f, 5.0f, 0.7f},
        {250.0f, 3.0f, 0.8f},
        {1000.0f, -2.0f, 1.0f},
        {3000.0f, -1.0f, 0.8f},
        {8000.0f, 4.0f, 0.7f},
        {16000.0f, 5.0f, 0.7f},
    },
};

#define NUM_EQ_PRESETS (sizeof(g_eq_presets) / sizeof(g_eq_presets[0]))

/* ── Limiter state ────────────────────────────────────────────────────── */

static struct {
    float threshold_linear;
    float envelope;      /* current gain reduction envelope */
    float release_coeff; /* per-sample release coefficient */
} g_limiter;

static void limiter_reset(void) {
    g_limiter.envelope = 1.0f;
}

static void limiter_set(float threshold_dB, float release_s, uint32_t sr) {
    g_limiter.threshold_linear = noc_db_to_linear(threshold_dB);
    if (sr == 0)
        sr = NOCTILIO_BASE_SAMPLE_RATE;
    if (release_s > 0.0f) {
        /* One-pole exponential release toward 1.0:
         * per-sample coefficient 1 - exp(-1 / (sr * release_s)). */
        g_limiter.release_coeff = 1.0f - __builtin_expf(-1.0f / ((float)sr * release_s));
    } else {
        g_limiter.release_coeff = 1.0f; /* instant release */
    }
}

/**
 * Process one stereo frame through the limiter. Returns the applied gain.
 */
static float limiter_process_frame(noctilio_stereo_f32_t *frame) {
    /* Peak detection — max of |L|, |R| */
    float peak_l = frame->left < 0.0f ? -frame->left : frame->left;
    float peak_r = frame->right < 0.0f ? -frame->right : frame->right;
    float peak = peak_l > peak_r ? peak_l : peak_r;

    /* Calculate required gain reduction. A non-positive threshold means the
     * limiter has not been configured yet — pass the signal through. */
    float target_gain = 1.0f;
    if (g_limiter.threshold_linear > 0.0f && peak > g_limiter.threshold_linear) {
        target_gain = g_limiter.threshold_linear / peak;
    }

    /* Smooth the gain envelope (attack = instant, release = exponential) */
    if (target_gain < g_limiter.envelope) {
        g_limiter.envelope = target_gain; /* instant attack */
    } else {
        g_limiter.envelope += g_limiter.release_coeff * (1.0f - g_limiter.envelope);
    }

    /* Apply */
    frame->left *= g_limiter.envelope;
    frame->right *= g_limiter.envelope;

    return g_limiter.envelope;
}

/* ── EQ band state (designed coefficients + definition cache) ─────────── */

static struct {
    bool valid;           /* cache matches the current bus */
    uint32_t sample_rate; /* rates the coefficients are designed against */
    noctilio_biquad_t filters[NOCTILIO_MAX_EQ_BANDS];
    bool active[NOCTILIO_MAX_EQ_BANDS];
    float freq_hz[NOCTILIO_MAX_EQ_BANDS];
    float gain_dB[NOCTILIO_MAX_EQ_BANDS];
    float q[NOCTILIO_MAX_EQ_BANDS];
} g_eq;

/* ── EQ band init (from presets or manual) ────────────────────────────── */

/**
 * Apply an EQ preset to the bus state. Direct field writes — no
 * get/mutate/set round-trip (bus state lives in this file now; the lazy
 * g_eq cache in noctilio_bus_process picks up the new definitions on the
 * next buffer via its per-band comparison).
 */
noctilio_err_t noctilio_bus_eq_set_preset(uint8_t preset_id) {
    if (preset_id >= NUM_EQ_PRESETS)
        return NOCTILIO_ERR_PARAM;

    const eq_band_preset_t *preset = g_eq_presets[preset_id];

    for (uint8_t i = 0; i < NOCTILIO_MAX_EQ_BANDS; i++) {
        g_noc.bus.eq[i].freq_hz = preset[i].freq;
        g_noc.bus.eq[i].gain_dB = preset[i].gain_db;
        g_noc.bus.eq[i].q = preset[i].q;
        g_noc.bus.eq[i].active = (preset[i].freq > 0.0f);
    }

    return NOCTILIO_OK;
}

noctilio_err_t noctilio_bus_eq_set_band(uint8_t band, float freq_hz, float gain_dB, float q) {
    if (band >= NOCTILIO_MAX_EQ_BANDS)
        return NOCTILIO_ERR_PARAM;

    g_noc.bus.eq[band].freq_hz = freq_hz;
    g_noc.bus.eq[band].gain_dB = gain_dB;
    g_noc.bus.eq[band].q = q;
    g_noc.bus.eq[band].active = (freq_hz > 0.0f);

    return NOCTILIO_OK;
}

noctilio_err_t noctilio_bus_limiter_set(float threshold_dB, float release_s) {
    g_noc.bus.limiter_threshold_dB = threshold_dB;
    g_noc.bus.limiter_release_s = release_s;
    /* The limiter coefficients below are derived from these fields —
     * re-derive them immediately at the engine sample rate (the same
     * rule noctilio_bus_set applies when it sees limiter settings move). */
    if (g_noc.initialised) {
        noctilio_bus_audio_reinit(g_noc.config.sample_rate);
    }
    return NOCTILIO_OK;
}

/* ── Master bus state (moved verbatim out of mixer.c) ───────────────────
 *
 * Bus state and bus processing now live in this one file. The two
 * comment-only protocols are gone: the limiter-change rule is a direct
 * noctilio_bus_audio_reinit() call below (not a cross-file convention),
 * and EQ edits are direct g_noc.bus writes picked up by the lazy g_eq
 * cache comparison in noctilio_bus_process(). */

/* ── Independent-pitch lifecycle (control path — see track.c) ─────────── */

void noc_bus_pitch_destroy(void) {
    noctilio_pitch_destroy(g_noc.bus_pitch);
    g_noc.bus_pitch = NULL;
    g_noc.bus_pitch_spill_n = 0;
}

static noctilio_err_t noc_bus_pitch_prime(void) {
    if (!noc_pitch_spill_prime(g_noc.bus_pitch, g_noc.bus_pitch_spill, NOC_PITCH_BUS_SPILL,
                               &g_noc.bus_pitch_spill_n)) {
        noc_bus_pitch_destroy();
        return NOCTILIO_ERR_NOMEM;
    }
    return NOCTILIO_OK;
}

noctilio_err_t noc_bus_pitch_recreate(void) {
    float semi = g_noc.bus.pitch_semitones;
    noc_bus_pitch_destroy();
    if (g_noc.bus.speed_pitch_linked || semi == 0.0f)
        return NOCTILIO_OK;
    g_noc.bus_pitch = noctilio_pitch_create(noc_pitch_new_rate(), 0, semi);
    if (!g_noc.bus_pitch)
        return NOCTILIO_ERR_NOMEM;
    return noc_bus_pitch_prime();
}

noctilio_err_t noctilio_bus_get(noctilio_bus_t *out) {
    if (!out)
        return NOCTILIO_ERR_PARAM;
    *out = g_noc.bus;
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_bus_set(const noctilio_bus_t *bus) {
    if (!bus)
        return NOCTILIO_ERR_PARAM;
    if (!isfinite(bus->pitch_semitones))
        return NOCTILIO_ERR_PARAM;

    /* An unlinked non-zero pitch is independent pitch shift through the
     * master vocoder (wired — same discipline as the track path). Clamp
     * to the verified range and ensure the context BEFORE installing, so
     * a NOMEM leaves the old bus (and old context) intact. */
    if (!bus->speed_pitch_linked && bus->pitch_semitones != 0.0f) {
        float semi =
            noc_clampf(bus->pitch_semitones, -NOC_PITCH_PUBLIC_MAX_SEMI, NOC_PITCH_PUBLIC_MAX_SEMI);
        noctilio_bus_t staged = *bus;
        staged.pitch_semitones = semi;
        if (g_noc.bus_pitch) {
            if (noctilio_pitch_configure(g_noc.bus_pitch, semi) != NOCTILIO_OK)
                return NOCTILIO_ERR_PARAM;
        } else {
            noctilio_pitch_ctx_t *ctx = noctilio_pitch_create(noc_pitch_new_rate(), 0, semi);
            if (!ctx)
                return NOCTILIO_ERR_NOMEM;
            noc_bus_pitch_destroy();
            g_noc.bus_pitch = ctx;
            if (noc_bus_pitch_prime() != NOCTILIO_OK)
                return NOCTILIO_ERR_NOMEM;
        }
        /* Fall through to the field install below (limiter rule etc.). */
        bool limiter_changed = staged.limiter_threshold_dB != g_noc.bus.limiter_threshold_dB ||
                               staged.limiter_release_s != g_noc.bus.limiter_release_s;
        g_noc.bus = staged;
        if (limiter_changed && g_noc.initialised) {
            noctilio_bus_audio_reinit(g_noc.config.sample_rate);
        }
        return NOCTILIO_OK;
    }

    /* Linked pitch is tape (no vocoder); a zero unlinked pitch needs none
     * either. Either way the master context must be gone. */
    noc_bus_pitch_destroy();

    /* If the limiter settings change, re-initialise the limiter at the
     * current engine sample rate so the new threshold/release take effect
     * immediately (the EQ cache compares its own copy and redesigns lazily). */
    bool limiter_changed = bus->limiter_threshold_dB != g_noc.bus.limiter_threshold_dB ||
                           bus->limiter_release_s != g_noc.bus.limiter_release_s;

    g_noc.bus = *bus;

    if (limiter_changed && g_noc.initialised) {
        noctilio_bus_audio_reinit(g_noc.config.sample_rate);
    }
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_bus_set_volume(float dB) {
    g_noc.bus.gain_dB = noc_clampf(dB, -60.0f, 6.0f);
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_bus_set_balance(float balance) {
    g_noc.bus.balance = noc_clampf(balance, -1.0f, 1.0f);
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_bus_set_speed(float speed) {
    g_noc.bus.speed = noc_clampf(speed, 0.25f, 4.0f);
    if (g_noc.bus.speed_pitch_linked) {
        /* tape mode: speed change implies pitch shift in semitones */
        g_noc.bus.pitch_semitones = 12.0f * __builtin_log2f(g_noc.bus.speed);
    }
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_bus_set_pitch(float semitones) {
    if (!isfinite(semitones))
        return NOCTILIO_ERR_PARAM;
    if (!g_noc.bus.speed_pitch_linked) {
        /* Unlinked pitch is independent pitch shift through the master
         * vocoder: pitch first on the nominal time scale would be the
         * track order, but at the master the sum is already rendered, so
         * the 1:1 stage runs post-speed on the summed buffer (net ratios
         * identical either way) before EQ/limiter. Verified range only:
         * clamp rather than emit mush past +-12. Zero frees the context
         * (back to the direct path). */
        semitones = noc_clampf(semitones, -NOC_PITCH_PUBLIC_MAX_SEMI, NOC_PITCH_PUBLIC_MAX_SEMI);
        if (semitones == 0.0f) {
            noc_bus_pitch_destroy();
            g_noc.bus.pitch_semitones = 0.0f;
            return NOCTILIO_OK;
        }
        if (g_noc.bus_pitch) {
            if (noctilio_pitch_configure(g_noc.bus_pitch, semitones) != NOCTILIO_OK)
                return NOCTILIO_ERR_PARAM;
        } else {
            noctilio_pitch_ctx_t *ctx = noctilio_pitch_create(noc_pitch_new_rate(), 0, semitones);
            if (!ctx)
                return NOCTILIO_ERR_NOMEM;
            noc_bus_pitch_destroy();
            g_noc.bus_pitch = ctx;
            if (noc_bus_pitch_prime() != NOCTILIO_OK)
                return NOCTILIO_ERR_NOMEM;
        }
        g_noc.bus.pitch_semitones = semitones;
        return NOCTILIO_OK;
    }
    /* Linked: tape behaviour — pitch derives the speed, no vocoder. */
    noc_bus_pitch_destroy();
    g_noc.bus.pitch_semitones = noc_clampf(semitones, -24.0f, 24.0f);
    g_noc.bus.speed = __builtin_powf(2.0f, g_noc.bus.pitch_semitones / 12.0f);
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_bus_set_speed_pitch_linked(bool linked) {
    g_noc.bus.speed_pitch_linked = linked;
    if (linked) {
        /* Linking abandons independent shift (tape rules again): the
         * readout stays until the next linked set_pitch derives speed. */
        noc_bus_pitch_destroy();
    }
    return NOCTILIO_OK;
}

/* ── Internal (noctilio_internal.h) ───────────────────────────────────── */

void noctilio_bus_limiter_reset(void) {
    limiter_reset();
}

void noctilio_bus_audio_reinit(uint32_t sample_rate) {
    noctilio_bus_t bus;
    noctilio_bus_get(&bus);
    limiter_set(bus.limiter_threshold_dB, bus.limiter_release_s, sample_rate);
    /* Coefficients are designed against the configured sample rate — never a
     * hardcoded 48 kHz. Marking the cache invalid forces a redesign on the
     * next noctilio_bus_process(). */
    g_eq.sample_rate = (sample_rate != 0) ? sample_rate : NOCTILIO_BASE_SAMPLE_RATE;
    g_eq.valid = false;
}

/* ── Bus processing (called per-buffer from mixer) ────────────────────── */

/**
 * Process the master bus on a stereo buffer in-place.
 * This applies: EQ → limiter → master gain → master balance.
 *
 * Called by the mixer after summing all tracks.
 */
void noctilio_bus_process(noctilio_stereo_f32_t *buf, uint32_t frames) {
    noctilio_bus_t bus;
    noctilio_bus_get(&bus);

    /* EQ — biquad cascade. Coefficients are cached per band and redesigned
     * ONLY when the band definition changes (or after a sample-rate
     * change); design never runs per buffer. Filter state is reset whenever
     * the coefficients change. */
    for (uint8_t b = 0; b < NOCTILIO_MAX_EQ_BANDS; b++) {
        bool changed = !g_eq.valid || g_eq.active[b] != bus.eq[b].active ||
                       g_eq.freq_hz[b] != bus.eq[b].freq_hz ||
                       g_eq.gain_dB[b] != bus.eq[b].gain_dB || g_eq.q[b] != bus.eq[b].q;

        if (changed) {
            g_eq.active[b] = bus.eq[b].active;
            g_eq.freq_hz[b] = bus.eq[b].freq_hz;
            g_eq.gain_dB[b] = bus.eq[b].gain_dB;
            g_eq.q[b] = bus.eq[b].q;

            if (bus.eq[b].active) {
                /* Band 0 = low shelf, top band = high shelf, the rest are
                 * peaking EQs (Audio EQ Cookbook types 5, 6, 4). */
                uint8_t type = (b == 0) ? 5u : (b == NOCTILIO_MAX_EQ_BANDS - 1) ? 6u : 4u;
                noctilio_biquad_design(&g_eq.filters[b], type, bus.eq[b].freq_hz, bus.eq[b].q,
                                       bus.eq[b].gain_dB, (float)g_eq.sample_rate);
                noctilio_biquad_reset(&g_eq.filters[b]);
            }
        }

        if (bus.eq[b].active) {
            noctilio_biquad_process_stereo(&g_eq.filters[b], buf, frames);
        }
    }
    g_eq.valid = true;

    /* Limiter */
    for (uint32_t i = 0; i < frames; i++) {
        limiter_process_frame(&buf[i]);
    }

    /* Master gain — user-facing gain is dB; convert once per buffer.
     * The -60 dB floor is volume policy; the limiter threshold above keeps
     * using pure noc_db_to_linear (no silence convention). */
    noctilio_gain_stereo_f32(buf, frames, noc_db_to_linear_floor(bus.gain_dB, -60.0f));

    /* Master balance — the master bus control is a BALANCE, not a pan law.
     * Applying the equal-power pan law on the bus would re-attenuate (by
     * 1/sqrt(2) at centre) a signal whose per-track placement already used
     * a pan law or balance — a centred stereo render would come out at
     * -6.02 dB. Balance is unity at centre and attenuate-only, so a
     * centred stereo render passes at exactly 0 dB. */
    noctilio_balance_stereo_f32(buf, frames, bus.balance);

    /* Output metering (audit P3/P4): fold the delivered samples into the
     * correlation/level sums. ~6 flops + 2 peak compares per frame. */
    for (uint32_t i = 0; i < frames; i++) {
        double l = (double)buf[i].left;
        double r = (double)buf[i].right;
        float al = buf[i].left < 0.0f ? -buf[i].left : buf[i].left;
        float ar = buf[i].right < 0.0f ? -buf[i].right : buf[i].right;
        g_meter.s_lr += l * r;
        g_meter.s_ll += l * l;
        g_meter.s_rr += r * r;
        if (al > g_meter.peak_l)
            g_meter.peak_l = al;
        if (ar > g_meter.peak_r)
            g_meter.peak_r = ar;
    }
    g_meter.frames += frames;
}
