/**
 * @file resample.c
 * @brief Noctilio resampler — linear interpolation, from scratch.
 *
 * Streaming linear-interpolation resampler. Supports arbitrary rates in
 * both directions (upsampling with ratio < 1 produces MORE output than
 * input), is allocation-free, and carries both the fractional phase and
 * the two trailing input frames across calls so consecutive DMA buffers
 * stay sample-continuous: a fractional-phase split is byte-identical to
 * one unsplit render. Also reports how many input frames were consumed,
 * so a caller with a short output buffer can re-feed the remainder.
 *
 * The phase vocoder (pitch.c) handles the high-quality pitch path.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include <math.h>

void noctilio_resample_linear(noctilio_resampler_t *res, const noctilio_stereo_f32_t *in,
                              uint32_t in_frames, noctilio_stereo_f32_t *out, uint32_t out_capacity,
                              uint32_t *out_frames, uint32_t *in_consumed) {
    if (!res || !out_frames || !in_consumed)
        return;
    *out_frames = 0;
    *in_consumed = 0;
    if (!in || !out || !(res->ratio > 0.0f))
        return;

    /* Local read position of the NEXT output. Negative values index the
     * cached boundary frames (frame -1 is boundary[1], -2 boundary[0]). */
    float pos = res->position;
    uint32_t written = 0;
    bool input_done = false;

    while (written < out_capacity) {
        if (pos < -3.0f || pos > 2147483647.0f)
            break; /* phase outside the representable window */
        int32_t idx = (int32_t)floorf(pos);
        noctilio_stereo_f32_t a, b;

        if (idx < -2) {
            break;
        } else if (idx == -2) {
            a = res->boundary[0];
            b = res->boundary[1];
        } else if (idx == -1) {
            if (in_frames == 0u) {
                input_done = true;
                break;
            }
            a = res->boundary[1];
            b = in[0];
        } else {
            uint32_t u = (uint32_t)idx;
            if (u >= in_frames) {
                input_done = true;
                break;
            }
            a = in[u];
            if (u + 1u < in_frames) {
                b = in[u + 1u];
            } else if (res->hold_tail) {
                /* Legacy one-shot tape mode: the final frame doubles as
                 * its own neighbour, reproducing the old held sample. */
                b = a;
            } else {
                /* The right neighbour is in the NEXT buffer. Defer this
                 * tap rather than emitting a held-frame approximation. */
                input_done = true;
                break;
            }
        }

        /* One F32 multiply-add per channel: identical expression on every
         * SIMD backend, so golden renders stay byte-identical. */
        float frac = pos - (float)idx;
        float inv_frac = 1.0f - frac;
        out[written].left = a.left * inv_frac + b.left * frac;
        out[written].right = a.right * inv_frac + b.right * frac;
        written++;
        pos += res->ratio;
    }

    /* Feed accounting. Input exhausted: every frame of this feed is now
     * represented by the cached pair, so the caller can hand us the next
     * contiguous buffer directly. Output exhausted: only the frames before
     * the next tap's left neighbour are done; the rest must be re-fed. */
    uint32_t consumed;
    if (input_done) {
        consumed = in_frames;
    } else if (pos <= 0.0f) {
        consumed = 0u;
    } else {
        float tail = floorf(pos);
        consumed = (tail >= (float)in_frames) ? in_frames : (uint32_t)tail;
    }

    if (consumed >= 2u) {
        res->boundary[0] = in[consumed - 2u];
        res->boundary[1] = in[consumed - 1u];
    } else if (consumed == 1u) {
        res->boundary[0] = res->boundary[1];
        res->boundary[1] = in[0];
    }
    res->position = pos - (float)consumed;

    *out_frames = written;
    *in_consumed = consumed;
}

void noctilio_speed_tape(const noctilio_stereo_f32_t *in, uint32_t in_frames,
                         noctilio_stereo_f32_t *out, uint32_t out_capacity, uint32_t *out_frames,
                         float rate) {
    if (!in || !out || !out_frames || rate <= 0.0f) {
        *out_frames = 0;
        return;
    }

    uint32_t consumed = 0;
    noctilio_resampler_t res = {.ratio = rate, .position = 0.0f, .hold_tail = true};
    noctilio_resample_linear(&res, in, in_frames, out, out_capacity, out_frames, &consumed);
}
