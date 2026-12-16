/**
 * @file mixer.c
 * @brief Noctilio mixer — render glue (noctilio_process).
 *
 * The engine singleton, track control, crossfade engine, and bus state now
 * live in engine.c / track.c / crossfade.c / bus.c respectively; this file
 * is the per-buffer render loop only, plus the tape-speed resampling that
 * makes track rate and bus speed real (audit I1).
 *
 * TAPE SPEED (rate = playback speed multiplier, 0.25..4.0):
 *
 * Each track owns a persistent noc_tape_t (resampler + ≤4-frame stash) in
 * the engine record. When track rate != 1.0 the decoded chunk runs through
 * the persistent resampler BEFORE gain/balance; the output stays the
 * requested frame count while the decoder consumes a proportionally
 * different number of input frames (rate 2.0 consumes ~2x, rate 0.5 ~0.5x).
 * The feed is sized by floor(position + remaining * rate) so the resampler
 * is never over-fed whole frames it would silently drop; any sub-frame
 * rounding tail is stashed for the next call, never skipped. The mixer
 * loops the decode until the output chunk is full or the source ends, so
 * under-consumption (rate < 1) never reads past the decoded chunk and
 * over-consumption (rate > 1) re-invokes the decode loop for the next
 * chunk. Tape state resets on load/seek/stop (noc_tape_reset).
 *
 * INDEPENDENT PITCH runs FIRST (duration-preserving phase vocoder on the
 * nominal time scale), tape resample second — see noc_pitch_feed. The
 * pitched output lags the source by the vocoder latency; position_frames
 * counts decoded source frames (pre-latency). Unlinked master pitch runs
 * the same 1:1 stage post-speed on the summed chunk (noc_bus_pitch_apply).
 *
 * The master bus speed uses the same persistent-resampler discipline on the
 * summed master buffer: track material is rendered at
 * floor(bus_phase + n * bus_speed) + guard frames into bus_tape_buf, then
 * reduced to the requested n frames through the persistent bus resampler,
 * honouring speed_pitch_linked (linked pitch derives speed; unlinked
 * non-zero pitch runs the master vocoder instead).
 *
 * The mixer runs on the audio task at DMA half-transfer rate.
 * 128 frames @ 48 kHz = 2.67 ms budget.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio_internal.h"
#include <string.h>

/* ── Tape state ───────────────────────────────────────────────────────── */

void noc_tape_reset(uint8_t track_id) {
    if (track_id >= NOCTILIO_MAX_TRACKS)
        return;
    g_noc.tape[track_id].rs.position = 0.0f;
    g_noc.tape[track_id].stash_n = 0;
}

void noc_bus_tape_reset(void) {
    g_noc.bus_tape.rs.position = 0.0f;
    g_noc.bus_tape.stash_n = 0;
}

/* ── Independent-pitch feed (render path) ───────────────────────────────
 *
 * COMPOSITION ORDER: pitch FIRST, then tape. The vocoder is
 * duration-preserving (same frame count, pitch x S) so it runs on the
 * nominal time scale; the tape resampler follows and changes duration
 * (speed and pitch move together there). Track pitch +7 with rate 2.0
 * therefore transposes twice (vocoder x1.498, tape x2.0) while consuming
 * input twice as fast — the two effects are independent by construction,
 * the same pitch-first order as the noctilio_speed_pitch offline
 * utility, minus the delay compensation a live stream cannot do (the
 * one-shot drops latency() warmup outputs; the live path emits them).
 *
 * POSITION/LATENCY: the vocoder is a delayed stream — output k answers
 * input k - latency(), and the first latency() outputs are zero-state
 * warmup. Each call takes its chunk from the prefilled spill first (true
 * warmup values), ALWAYS feeds exactly that many fresh source frames
 * (banking them into the spill for future takes), then takes the
 * remainder. position_frames therefore counts decoded SOURCE frames
 * (pre-latency) at exactly the output rate: the heard audio trails the
 * reported position by latency() frames of the live context. Heard
 * position = position - latency (clamped at 0). Banking replaces takes
 * 1:1 from the very first call, so the spill level stands at ~latency
 * (the live delay line itself) and chunked processing is bit-identical
 * to whole-buffer — same prime prefix, same staged stream.
 *
 * EOF: the source ended mid-chunk. The current chunk is tail-filled with
 * zero-driven responses (real tail content for this chunk); tail past
 * this chunk is truncated and the track stops. Position advances only by
 * real decoded frames.
 *
 * Only noctilio_pitch_process runs here, on the live context the control
 * path owns (no create/configure — configure() calloc's a 3N-float
 * normaliser scratch, which must never run on the audio task). A NULL
 * context with non-zero pitch (control-path create failed) returns NOMEM
 * — the track stops — rather than rendering unpitched while storing a
 * non-zero shift. */

static noctilio_err_t noc_pitch_feed(uint8_t t, noctilio_stereo_f32_t *dst, uint32_t want,
                                     uint32_t *got, bool *eof) {
    noctilio_track_t *tr = &g_noc.tracks[t];
    noctilio_pitch_ctx_t *ctx = g_noc.pitch[t];
    uint32_t have;
    uint32_t fed;
    bool src_eof = false;
    *got = 0;
    *eof = false;
    if (want == 0)
        return NOCTILIO_OK;
    if (tr->pitch_semitones == 0.0f) { /* ctx legitimately NULL here */
        /* Fast path: bit-identical to the pre-pitch render. */
        uint32_t g = 0;
        noctilio_err_t derr = noctilio_decode_read(g_noc.codec_ctx[t], dst, want, &g);
        /* EOF is a normal end of stream, not a failure: the count is still
         * valid. Only genuine errors stop the track. */
        if (derr != NOCTILIO_OK && derr != NOCTILIO_ERR_EOF)
            return derr;
        tr->position_frames += g;
        *got = g;
        *eof = (derr == NOCTILIO_ERR_EOF || g < want);
        return NOCTILIO_OK;
    }
    if (!ctx)
        return NOCTILIO_ERR_NOMEM; /* control-path create failed: stop loud */
    /* Take from the prefilled spill first (oldest stream content). */
    {
        uint32_t take = g_noc.pitch_spill_n[t];
        if (take > want)
            take = want;
        for (uint32_t i = 0; i < take; i++)
            dst[i] = g_noc.pitch_spill[t][i];
        if (take < g_noc.pitch_spill_n[t]) {
            memmove(g_noc.pitch_spill[t], g_noc.pitch_spill[t] + take,
                    (size_t)(g_noc.pitch_spill_n[t] - take) * sizeof(*dst));
        }
        g_noc.pitch_spill_n[t] -= (uint16_t)take;
        have = take;
    }
    /* Always feed `want` fresh source frames (banking replaces takes 1:1
     * from the first call, so position advances at exactly output rate
     * even while takes come from the prime). Drain generously into the
     * spill for future takes; EOF feeds zeros (tail responses, no
     * position advance) and stops the track after this chunk. */
    for (fed = 0; fed < want;) {
        uint32_t piece = want - fed;
        uint32_t g_raw = 0;
        noctilio_err_t derr;
        if (piece > 512u)
            piece = 512u;
        if (piece > g_noc.pitch_tmp_cap)
            piece = g_noc.pitch_tmp_cap;
        if (piece == 0)
            break; /* defensive: pitch_tmp smaller than a hop (unreachable) */
        if (!src_eof) {
            derr = noctilio_decode_read(g_noc.codec_ctx[t], g_noc.pitch_tmp, piece, &g_raw);
            /* EOF still carries the frames it decoded; treat it like the
             * old short-count signal, never like an error. */
            if (derr != NOCTILIO_OK && derr != NOCTILIO_ERR_EOF)
                return derr;
            tr->position_frames += g_raw;
            if (derr == NOCTILIO_ERR_EOF || g_raw < piece)
                src_eof = true; /* clean source EOF: zeros below */
        }
        if (src_eof && g_raw == 0) {
            memset(g_noc.pitch_tmp, 0, (size_t)piece * sizeof(*g_noc.pitch_tmp));
            g_raw = piece;
        }
        if (g_raw > 0) {
            uint32_t room = (uint32_t)NOC_PITCH_TRACK_SPILL - (uint32_t)g_noc.pitch_spill_n[t];
            uint32_t g = 0;
            noctilio_err_t perr;
            if (room == 0)
                break; /* defensive: vocoder holds the excess (bounded) */
            perr = noctilio_pitch_process(ctx, g_noc.pitch_tmp, g_raw,
                                          g_noc.pitch_spill[t] + g_noc.pitch_spill_n[t],
                                          room, &g);
            if (perr != NOCTILIO_OK)
                return perr;
            g_noc.pitch_spill_n[t] += (uint16_t)g;
        }
        fed += piece;
    }
    /* Second take: serve the remainder from what this call banked. Takes
     * always consume the oldest spilled content, so chunked processing
     * delivers the exact prime-then-staged prefix sequence whole-buffer
     * does. */
    if (have < want) {
        uint32_t take2 = g_noc.pitch_spill_n[t];
        if (take2 > want - have)
            take2 = want - have;
        for (uint32_t i = 0; i < take2; i++)
            dst[have + i] = g_noc.pitch_spill[t][i];
        if (take2 < g_noc.pitch_spill_n[t]) {
            memmove(g_noc.pitch_spill[t], g_noc.pitch_spill[t] + take2,
                    (size_t)(g_noc.pitch_spill_n[t] - take2) * sizeof(*dst));
        }
        g_noc.pitch_spill_n[t] -= (uint16_t)take2;
        have += take2;
    }
    if (have < want) {
        /* Unreachable post-prime (prime >= 1025 > any DMA chunk, and the
         * bank above refills): warmup-equivalent zeros keep it full. */
        memset(dst + have, 0, (size_t)(want - have) * sizeof(*dst));
        have = want;
    }
    *got = have;
    *eof = src_eof;
    return NOCTILIO_OK;
}

/* ── Master pitch apply (render path) ───────────────────────────────────
 *
 * The 1:1 stage runs post-speed on the summed master chunk (net ratios
 * identical either way), before EQ/limiter so metering hears the pitched
 * mix. Take-first from the prefilled spill, then bank the whole chunk
 * (hop-sized pieces) with a generous drain into the spill: steady state
 * is self-sustaining (conservation), the prime covers exactly the warmup
 * deficit, so chunked processing is bit-identical to whole-buffer and no
 * zeros are padded past warmup. No EOF concept at the master (tracks
 * zero-pad individually before the sum). */

void noc_bus_pitch_apply(noctilio_stereo_f32_t *dst, uint32_t n) {
    noctilio_pitch_ctx_t *ctx = g_noc.bus_pitch;
    uint32_t take, have, fed;
    if (!ctx || g_noc.bus.speed_pitch_linked || g_noc.bus.pitch_semitones == 0.0f)
        return;
    if (n == 0 || !dst || !g_noc.pitch_tmp)
        return;
    if (n > g_noc.pitch_tmp_cap)
        return; /* defensive: callers chunk by buffer_frames (pitch_tmp fits) */
    /* Raw copy first: with a shift active out must not alias in. */
    for (uint32_t i = 0; i < n; i++)
        g_noc.pitch_tmp[i] = dst[i];
    take = g_noc.bus_pitch_spill_n;
    if (take > n)
        take = n;
    for (uint32_t i = 0; i < take; i++)
        dst[i] = g_noc.bus_pitch_spill[i];
    if (take < g_noc.bus_pitch_spill_n) {
        memmove(g_noc.bus_pitch_spill, g_noc.bus_pitch_spill + take,
                (size_t)(g_noc.bus_pitch_spill_n - take) * sizeof(*dst));
    }
    g_noc.bus_pitch_spill_n -= (uint16_t)take;
    have = take;
    /* Bank the chunk in hop-sized pieces, draining generously into the
     * spill for future takes. Any chunking is bit-identical (pitch.c). */
    fed = 0;
    while (fed < n) {
        uint32_t piece = n - fed;
        uint32_t room, g = 0;
        if (piece > 512u)
            piece = 512u;
        room = (uint32_t)NOC_PITCH_BUS_SPILL - (uint32_t)g_noc.bus_pitch_spill_n;
        if (room == 0)
            break; /* defensive: vocoder holds the excess (bounded, safe) */
        if (piece > room)
            piece = room;
        if (noctilio_pitch_process(ctx, g_noc.pitch_tmp + fed, piece,
                                   g_noc.bus_pitch_spill + g_noc.bus_pitch_spill_n, room,
                                   &g) != NOCTILIO_OK)
            break; /* defensive: keep prior takes, leave the chunk short */
        g_noc.bus_pitch_spill_n += (uint16_t)g;
        fed += piece;
    }
    /* Second take: chunks larger than the prime are served from what this
     * call just banked (oldest first — the stream order). Takes always
     * consume the oldest spilled content, so chunked processing delivers
     * the exact prime-then-staged prefix sequence whole-buffer does. */
    if (have < n) {
        uint32_t take2 = g_noc.bus_pitch_spill_n;
        if (take2 > n - have)
            take2 = n - have;
        for (uint32_t i = 0; i < take2; i++)
            dst[have + i] = g_noc.bus_pitch_spill[i];
        if (take2 < g_noc.bus_pitch_spill_n) {
            memmove(g_noc.bus_pitch_spill, g_noc.bus_pitch_spill + take2,
                    (size_t)(g_noc.bus_pitch_spill_n - take2) * sizeof(*dst));
        }
        g_noc.bus_pitch_spill_n -= (uint16_t)take2;
        have += take2;
    }
    if (have < n) {
        /* Unreachable post-prime (prime latency >= 1025 > any DMA chunk,
         * and the bank above refills): warmup-equivalent zeros keep the
         * chunk full. */
        memset(dst + have, 0, (size_t)(n - have) * sizeof(*dst));
    }
}

/* ── Tape-speed track produce ───────────────────────────────────────────
 *
 * Produce up to n frames of track t's source material (post tape-speed,
 * pre gain/balance) into out (capacity n). Returns frames produced; *eof
 * is set when the source ended (caller stops the track and treats the
 * shortfall as silence — out's tail is left untouched).
 *
 * rate == 1.0 with pitch == 0 takes the direct path: decode straight into
 * out, exactly the pre-tape behaviour, so rate 1.0 is bit-identical to the
 * old output. rate == 1.0 with pitch != 0 runs the pitch stage only (1:1).
 * Otherwise the decoded chunk runs through the pitch stage first (pitch
 * 0 bypasses it bit-identically) and then the persistent resampler.
 *
 * rate != 1.0 runs the decoded chunk through the track's PERSISTENT
 * resampler (ratio mirrors the live rate, so a mid-stream rate change keeps
 * the phase). The feed is sized as floor(position + remaining * rate) —
 * never more whole frames than the output taps — so nothing decoded is
 * silently dropped; the only rounding tail (sub-frame, tiny-buffer case)
 * is stashed for the next call. The decode loop re-invokes the codec while
 * the output chunk is unfilled, so rate > 1 consumes further input chunks
 * and rate < 1 leaves the file cursor exactly where the taps ended.
 */

/* The tail-carry invariant is shared by the track and bus resampler loops:
 * when the tap head ends BEFORE the feed, frames at/after the true end belong
 * to the next call and move to the front of the feed; otherwise the API's own
 * carry points into the next contiguous feed and nothing is held. Keep the
 * phase and the frame order identical in both paths, including the defensive
 * clamp to the bounded stash. Only the CALLER decides where the held frames
 * are copied out: the track loop drains its stash at the end of the outer
 * loop, while the bus loop stores it immediately. Vocoder spill is a
 * different state machine and is deliberately not touched here. */
static void noc_resample_carry(noc_tape_t *tp, noctilio_stereo_f32_t *work,
                               uint32_t in, float pos_end, uint32_t *have) {
    if (pos_end < (float)in) {
        uint32_t keep = (uint32_t)pos_end;
        uint32_t left = (keep < in) ? in - keep : 0u;
        if (left > NOC_TAPE_STASH_FRAMES) {
            /* Unreachable by construction (over-feed is < 2 frames); clamp
             * defensively by dropping the oldest instead of overflowing. */
            keep = in - NOC_TAPE_STASH_FRAMES;
            left = NOC_TAPE_STASH_FRAMES;
        }
        if (left > 0u) {
            memmove(work, work + keep,
                    (size_t)left * sizeof(*work));
        }
        *have = left;
        tp->rs.position = pos_end - (float)keep;
    } else {
        /* Under-fed or exact: the carry already points into the next
         * contiguous feed; re-derive it explicitly so the phase never
         * depends on the capacity-guard reset path. */
        *have = 0u;
        tp->stash_n = 0u;
        tp->rs.position = pos_end - (float)in;
    }
}

static uint32_t noc_tape_produce(uint8_t t, noctilio_stereo_f32_t *out, uint32_t n, bool *eof) {
    noctilio_track_t *tr = &g_noc.tracks[t];
    noc_tape_t *tp = &g_noc.tape[t];
    float rate = tr->rate;
    uint32_t work_cap = g_noc.config.buffer_frames;
    noctilio_stereo_f32_t *work = g_noc.mix_buf_a;

    *eof = false;
    if (n == 0)
        return 0;

    tp->rs.ratio = rate;

    /* Direct path: bit-identical to the pre-tape render. The pitch-0 +
     * rate-1.0 combination never touches the vocoder (no latency, no
     * warmup), so the old output is reproduced exactly. Any pitch runs
     * the feed through noc_pitch_feed first (pitch THEN tape). */
    if (rate == 1.0f && tr->pitch_semitones == 0.0f) {
        uint32_t decoded = 0;
        noctilio_err_t derr = noctilio_decode_read(g_noc.codec_ctx[t], out, n, &decoded);
        /* EOF is normal end-of-stream: consume the frames it handed back.
         * Genuine errors still stop this track. */
        if (derr != NOCTILIO_OK && derr != NOCTILIO_ERR_EOF) {
            *eof = true;
            return 0;
        }
        tr->position_frames += decoded;
        if (derr == NOCTILIO_ERR_EOF || decoded < n)
            *eof = true;
        return decoded;
    }

    /* Pitched rate-1.0: no resampling — the pitch stage produces the
     * chunk directly (still 1:1, still pre-latency position). */
    if (rate == 1.0f) {
        uint32_t got = 0;
        bool feed_eof = false;
        if (noc_pitch_feed(t, out, n, &got, &feed_eof) != NOCTILIO_OK) {
            *eof = true;
            return 0;
        }
        if (feed_eof)
            *eof = true;
        return got;
    }

    /* Stash prime: trailing frame(s) the last chunk could not tap stay at
     * the head of the feed so the stream stays sample-exact. */
    uint32_t have = tp->stash_n;
    if (have > work_cap)
        have = work_cap;
    for (uint32_t i = 0; i < have; i++)
        work[i] = tp->stash[i];
    tp->stash_n = 0;

    bool dead = false; /* decode layer failed; drain stash, then stop */
    uint32_t prod = 0;
    while (prod < n) {
        uint32_t rem = n - prod;

        /* Desired whole feed: floor keeps us at/under the last tap so the
         * resampler is never over-fed frames it would drop. The +1 progress
         * guard keeps the tap head strictly inside the feed. */
        uint32_t take = (uint32_t)(tp->rs.position + (float)rem * rate);
        uint32_t pos_u = (uint32_t)tp->rs.position;
        if (take < pos_u + 1u)
            take = pos_u + 1u;
        if (take < 1u)
            take = 1u;

        if (take > have && !dead) {
            uint32_t need = take - have;
            uint32_t room = (work_cap > have) ? work_cap - have : 0u;
            uint32_t fresh = (need < room) ? need : room;
            if (fresh > 0) {
                /* Pitch-first feed: decoded chunk through the vocoder
                 * (or straight decode at pitch 0 — identical), position
                 * advances by decoded source frames inside. */
                uint32_t got = 0;
                bool feed_eof = false;
                noctilio_err_t ferr = noc_pitch_feed(t, work + have, fresh, &got, &feed_eof);
                if (ferr != NOCTILIO_OK) {
                    dead = true;
                    *eof = true;
                } else {
                    have += got;
                    if (feed_eof)
                        *eof = true;
                }
            }
        }

        uint32_t in = (have < take) ? have : take;
        if (in == 0)
            break; /* EOF drained: nothing left to tap */

        float pos_before = tp->rs.position;
        uint32_t got = 0;
        uint32_t consumed = 0;
        /* The tape feed is sized for exactly this chunk's taps; keep its
         * established held-final-sample counts (the stash carries the
         * untapped tail). */
        tp->rs.hold_tail = true;
        noctilio_resample_linear(&tp->rs, work, in, out + prod, rem, &got, &consumed);
        (void)consumed; /* informational here; the phase carry below owns the tail */
        float pos_end_true = pos_before + (float)got * rate;
        prod += got;

        /* Over-fed (only the sub-frame rounding case) holds the tail for
         * the next call; exact/under-fed re-derives the contiguous carry. */
        noc_resample_carry(tp, work, in, pos_end_true, &have);

        if (got == 0) {
            if (*eof)
                break;
            /* No progress with input remaining: the tap head sits past a
             * pathologically small feed (buffer_frames < rate, never in
             * real configs). Skip the stale feed but keep the phase, so
             * the loop always terminates. */
            tp->rs.position = pos_before - (float)in;
            if (tp->rs.position < 0.0f)
                tp->rs.position = 0.0f;
            have = 0;
        }
    }

    /* Carry whole untapped frames to the next call (bounded: <= 2). */
    if (have > NOC_TAPE_STASH_FRAMES)
        have = NOC_TAPE_STASH_FRAMES;
    for (uint32_t i = 0; i < have; i++)
        tp->stash[i] = work[i];
    tp->stash_n = (uint8_t)have;

    return prod;
}

/* ── Track summing (tape-aware, bus-agnostic) ───────────────────────────
 *
 * Render every PLAYING/CROSSFADING track's tape-adjusted material, apply
 * per-track volume/balance plus the crossfade curve, and ADD into dst
 * (dst must be zeroed by the caller; only produced frames are touched so
 * an EOF shortfall leaves silence). Track bookkeeping: position advances
 * by consumed SOURCE frames inside noc_tape_produce; a track whose source
 * ended stops here. */

static void noc_render_tracks_add(noctilio_stereo_f32_t *dst, uint32_t n) {
    for (uint8_t t = 0; t < NOCTILIO_MAX_TRACKS; t++) {
        noctilio_track_t *tr = &g_noc.tracks[t];
        if (tr->state != NOCTILIO_TRACK_PLAYING && tr->state != NOCTILIO_TRACK_CROSSFADING) {
            continue;
        }
        if (!g_noc.codec_ctx[t] || !g_noc.mix_buf_b)
            continue;

        /* Tape-speed source material (pre gain/balance). */
        bool eof = false;
        uint32_t produced = noc_tape_produce(t, g_noc.mix_buf_b, n, &eof);

        /* Per-track volume and placement. Mono sources (track channels
         * == 1) use the equal-power PAN LAW to place the mono signal in
         * the stereo field. Stereo sources (channels == 2) use the
         * attenuate-only BALANCE law: a pan control on stereo material is
         * really a balance — unity at centre, never boosting. A track
         * whose channel count is not exactly 1 (0 = unset) is treated as
         * stereo: balance at centre is unity, whereas a bogus mono
         * classification would apply a pan law and cost 3 dB. */
        float gain = noc_db_to_linear_floor(tr->volume_dB, -60.0f);
        noctilio_gain_stereo_f32(g_noc.mix_buf_b, produced, gain);
        if (tr->channels == 1) {
            noctilio_pan_stereo_f32(g_noc.mix_buf_b, produced, tr->balance);
        } else {
            noctilio_balance_stereo_f32(g_noc.mix_buf_b, produced, tr->balance);
        }

        /* Crossfade curve (reuses the shared crossfade_gain helper: the
         * fade-out side is mapped to track 0 and the fade-in side to
         * track 1 of the helper, whatever the from/to assignment). */
        if (g_noc.xfade.active && (t == g_noc.xfade.from_track || t == g_noc.xfade.to_track)) {
            float progress =
                (g_noc.xfade.total_frames > 0)
                    ? (float)g_noc.xfade.position_frames / (float)g_noc.xfade.total_frames
                    : 1.0f;
            if (progress > 1.0f)
                progress = 1.0f;
            float xg = (t == g_noc.xfade.from_track)
                           ? noc_xfade_gain(0, progress, g_noc.xfade.curve)
                           : noc_xfade_gain(1, progress, g_noc.xfade.curve);
            if (xg != 1.0f) {
                noctilio_gain_stereo_f32(g_noc.mix_buf_b, produced, xg);
            }
        }

        /* Sum into the destination. */
        for (uint32_t i = 0; i < produced; i++) {
            dst[i].left += g_noc.mix_buf_b[i].left;
            dst[i].right += g_noc.mix_buf_b[i].right;
        }

        /* Stop at end of stream. This branch is reached only while the
         * track is PLAYING/CROSSFADING (see the loop guard above), so the
         * bit is raised exactly once on the transition to STOPPED: later
         * renders skip the track, and a manual stop() never comes through
         * here. */
        if (eof) {
            noc_event_set(t == 0u ? NOCTILIO_EVENT_TRACK0_EOF
                                  : NOCTILIO_EVENT_TRACK1_EOF);
            tr->state = NOCTILIO_TRACK_STOPPED;
        }
    }
}

/* ── Rendering ────────────────────────────────────────────────────────── */

/**
 * Render one buffer of audio — the engine's audio entry point.
 * See include/noctilio/noctilio.h for the full contract.
 */
noctilio_err_t noctilio_process(noctilio_stereo_f32_t *out, uint32_t frames) {
    if (!out)
        return NOCTILIO_ERR_PARAM;

    /* Start from silence so any gap in the mix is explicitly zero. */
    memset(out, 0, (size_t)frames * sizeof(*out));

    if (!g_noc.initialised)
        return NOCTILIO_ERR_STATE;

    float bus_speed = g_noc.bus.speed;

    if (bus_speed == 1.0f) {
        /* Straight path: render tracks at the requested count. */
        uint32_t chunk = g_noc.config.buffer_frames;
        if (chunk == 0)
            chunk = frames;

        uint32_t done = 0;
        while (done < frames) {
            uint32_t n = frames - done;
            if (n > chunk)
                n = chunk;
            noctilio_stereo_f32_t *mix = out + done;

            noc_render_tracks_add(mix, n);

            /* Master independent pitch (unlinked only): 1:1 post-speed
             * stage on the summed chunk, before EQ/limiter. */
            noc_bus_pitch_apply(mix, n);

            /* Advance the crossfade; the completion rule (demote the
             * from-track to STOPPED) is owned by the crossfade module. */
            if (g_noc.xfade.active) {
                noc_xfade_advance(n);
            }

            done += n;
        }
    } else {
        /* Master tape speed: render track material at the speed-adjusted
         * count into the inner buffer, then reduce to the requested count
         * through the PERSISTENT bus resampler (same feed-sizing and stash
         * discipline as the track path above). */
        noc_tape_t *bt = &g_noc.bus_tape;
        bt->rs.ratio = bus_speed;

        uint32_t chunk = g_noc.config.buffer_frames;
        if (chunk == 0)
            chunk = frames;

        uint32_t done = 0;
        while (done < frames) {
            uint32_t n = frames - done;
            if (n > chunk)
                n = chunk;
            noctilio_stereo_f32_t *mix = out + done;

            /* Inner frame count: floor keeps the bus resampler at/under
             * the last tap (never drops rendered material); the +1 guard
             * keeps the tap head inside the feed. Capped by the init-sized
             * inner buffer — the track loop below re-invokes per chunk,
             * so a cap only means more inner iterations, never a skip. */
            uint32_t inner_need = (uint32_t)(bt->rs.position + (float)n * bus_speed);
            uint32_t bpos_u = (uint32_t)bt->rs.position;
            if (inner_need < bpos_u + 1u)
                inner_need = bpos_u + 1u;
            if (inner_need < 1u)
                inner_need = 1u;
            if (inner_need > g_noc.bus_tape_cap)
                inner_need = g_noc.bus_tape_cap;

            /* Prime with the bus stash, then render track material. */
            uint32_t bhave = bt->stash_n;
            if (bhave > inner_need)
                bhave = inner_need;
            for (uint32_t i = 0; i < bhave; i++)
                g_noc.bus_tape_buf[i] = bt->stash[i];
            bt->stash_n = 0;

            /* Render tracks in buffer_frames-sized pieces until the inner
             * feed is full (tracks zero-pad at EOF via the add helper, so
             * the feed is always exactly inner_need frames). */
            uint32_t inner_done = bhave;
            while (inner_done < inner_need) {
                uint32_t piece = inner_need - inner_done;
                if (piece > chunk)
                    piece = chunk;
                memset(g_noc.bus_tape_buf + inner_done, 0,
                       (size_t)piece * sizeof(*g_noc.bus_tape_buf));
                noc_render_tracks_add(g_noc.bus_tape_buf + inner_done, piece);
                inner_done += piece;
            }

            /* Reduce to the requested count through the bus resampler. */
            float bpos_before = bt->rs.position;
            uint32_t bout = 0;
            uint32_t bconsumed = 0;
            bt->rs.hold_tail = true; /* established bus tape tap/hold counts */
            noctilio_resample_linear(&bt->rs, g_noc.bus_tape_buf, inner_need, mix, n, &bout,
                                     &bconsumed);
            (void)bconsumed; /* informational; the bus carry below owns the tail */
            float bpos_end = bpos_before + (float)bout * bus_speed;

            noc_resample_carry(bt, g_noc.bus_tape_buf, inner_need, bpos_end,
                               &bhave);
            /* The bus stash is stored here rather than at the end of an
             * outer loop: this is the last user of the bus feed this chunk. */
            for (uint32_t i = 0; i < bhave; i++)
                bt->stash[i] = g_noc.bus_tape_buf[i];
            bt->stash_n = (uint8_t)bhave;
            /* bout < n is unreachable here: the inner feed is always full
             * (zero-padded), and inner_need >= floor(phase + n*speed) taps
             * every output. mix's tail stays silent from the entry memset
             * regardless. */
            noc_bus_pitch_apply(mix, n);

            /* Advance the crossfade on the OUTPUT clock. */
            if (g_noc.xfade.active) {
                noc_xfade_advance(n);
            }

            done += n;
        }
    }

    /* Master bus: EQ → limiter → master gain → master balance. */
    noctilio_bus_process(out, frames);

    return NOCTILIO_OK;
}
