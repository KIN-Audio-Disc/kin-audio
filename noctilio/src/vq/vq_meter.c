/**
 * @file vq_meter.c
 * @brief Shared stereo meter: RMS dBFS L/R, sample peaks, correlation.
 *
 * The meter state is caller-owned and fixed-size. No allocator, no engine
 * singleton, no clock: the same struct can be embedded in a wasm ABI, a
 * firmware task or a host test. Double accumulators match the bus meter's
 * precision (a float sum of squares would quantise past 2^13 frames); the
 * signal path itself stays F32.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "vq/vq_internal.h"
#include "noctilio_internal.h" /* shared noc_clampf helper */

#include <math.h>
#include <string.h>

void noctilio_vq_meter_init(noctilio_vq_meter_t *meter) {
    if (meter)
        memset(meter, 0, sizeof(*meter));
}

void noctilio_vq_meter_reset(noctilio_vq_meter_t *meter) {
    noctilio_vq_meter_init(meter);
}

static void noc_vq_meter_one(noctilio_vq_meter_t *m, float l, float r) {
    float al = (l < 0.0f) ? -l : l;
    float ar = (r < 0.0f) ? -r : r;
    m->sum_lr += (double)l * (double)r;
    m->sum_ll += (double)l * (double)l;
    m->sum_rr += (double)r * (double)r;
    if (al > m->peak_l)
        m->peak_l = al;
    if (ar > m->peak_r)
        m->peak_r = ar;
    m->frames++;
}

noctilio_err_t noctilio_vq_meter_feed_f32(noctilio_vq_meter_t *meter,
                                          const noctilio_stereo_f32_t *pcm,
                                          uint32_t frames) {
    uint32_t i;
    if (!meter)
        return NOCTILIO_ERR_PARAM;
    if (frames == 0u)
        return NOCTILIO_OK;
    if (!pcm)
        return NOCTILIO_ERR_PARAM;
    for (i = 0u; i < frames; i++) {
        float l = pcm[i].left;
        float r = pcm[i].right;
        if (!isfinite(l) || !isfinite(r))
            continue; /* exclude bad frames, never poison the accumulators */
        noc_vq_meter_one(meter, l, r);
    }
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_vq_meter_feed_s16(noctilio_vq_meter_t *meter,
                                          const noctilio_stereo_s16_t *pcm,
                                          uint32_t frames) {
    uint32_t i;
    if (!meter)
        return NOCTILIO_ERR_PARAM;
    if (frames == 0u)
        return NOCTILIO_OK;
    if (!pcm)
        return NOCTILIO_ERR_PARAM;
    for (i = 0u; i < frames; i++) {
        float l = (float)pcm[i].left / 32768.0f;
        float r = (float)pcm[i].right / 32768.0f;
        noc_vq_meter_one(meter, l, r);
    }
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_vq_meter_levels(const noctilio_vq_meter_t *meter,
                                        float *rms_db_l, float *rms_db_r,
                                        float *peak_l, float *peak_r) {
    if (!meter || !rms_db_l || !rms_db_r || !peak_l || !peak_r)
        return NOCTILIO_ERR_PARAM;
    if (meter->frames == 0u)
        return NOCTILIO_ERR_NOT_FOUND;
    *rms_db_l = (meter->sum_ll > 0.0)
                    ? 10.0f * log10f((float)(meter->sum_ll /
                                             (double)meter->frames))
                    : -INFINITY;
    *rms_db_r = (meter->sum_rr > 0.0)
                    ? 10.0f * log10f((float)(meter->sum_rr /
                                             (double)meter->frames))
                    : -INFINITY;
    *peak_l = meter->peak_l;
    *peak_r = meter->peak_r;
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_vq_meter_correlation(const noctilio_vq_meter_t *meter,
                                             float *out) {
    double den;
    if (!meter || !out)
        return NOCTILIO_ERR_PARAM;
    if (meter->frames == 0u)
        return NOCTILIO_ERR_NOT_FOUND;
    den = sqrt(meter->sum_ll * meter->sum_rr);
    if (den <= 0.0) {
        *out = 0.0f;
        return NOCTILIO_OK;
    }
    *out = noc_clampf((float)(meter->sum_lr / den), -1.0f, 1.0f);
    return NOCTILIO_OK;
}
