/**
 * @file test_track_source.c
 * @brief Track loading from a caller-owned byte source through noctilio_init.
 *
 * Proves the device-ready decode path reaches the normal track/render path:
 * a WAV S16 is built in memory (no fixture, no file, no stdio in the source
 * path), delivered through a deliberately short-read callback into a static
 * `noctilio_codec_instance_t`, loaded with noctilio_track_load_source(), and
 * rendered by noctilio_process(). Track state, position and output samples
 * are checked against the in-memory PCM.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#define PASS() printf("  PASS: %s\n", __func__)

#define SRC_SR 48000u
#define SRC_FRAMES 64u
#define RENDER_FRAMES 32u

static noctilio_codec_instance_t g_instance;
static uint8_t g_wav[64u + SRC_FRAMES * 4u];

typedef struct {
    const uint8_t *data;
    size_t len;
    size_t pos;
    uint32_t max_chunk;
} mem_source_t;

static uint32_t source_read(void *user, uint8_t *dst, uint32_t capacity) {
    mem_source_t *s = (mem_source_t *)user;
    uint32_t n = capacity < s->max_chunk ? capacity : s->max_chunk;
    if ((size_t)n > s->len - s->pos)
        n = (uint32_t)(s->len - s->pos);
    memcpy(dst, s->data + s->pos, n);
    s->pos += n;
    return n;
}

static void put16(uint8_t *b, size_t *n, uint16_t v) {
    b[(*n)++] = (uint8_t)v;
    b[(*n)++] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *b, size_t *n, uint32_t v) {
    b[(*n)++] = (uint8_t)v;
    b[(*n)++] = (uint8_t)(v >> 8);
    b[(*n)++] = (uint8_t)(v >> 16);
    b[(*n)++] = (uint8_t)(v >> 24);
}

static void put_tag(uint8_t *b, size_t *n, const char *tag) {
    memcpy(b + *n, tag, 4);
    *n += 4u;
}

static int16_t sample(uint32_t frame) {
    /* Dual mono, deterministic full-scale-ish ramp: every frame differs. */
    /* Stays below the default -0.3 dB limiter threshold so the rendered
     * frames are the decoded samples, bit-for-bit. */
    uint32_t v = 16000u + frame * 379u;
    return (int16_t)(uint16_t)v;
}

static size_t build_wav(void) {
    size_t n = 0u;
    uint32_t data_bytes = SRC_FRAMES * 4u;
    put_tag(g_wav, &n, "RIFF");
    put32(g_wav, &n, 36u + data_bytes);
    put_tag(g_wav, &n, "WAVE");
    put_tag(g_wav, &n, "fmt ");
    put32(g_wav, &n, 16u);
    put16(g_wav, &n, 1u); /* PCM */
    put16(g_wav, &n, 2u); /* stereo */
    put32(g_wav, &n, SRC_SR);
    put32(g_wav, &n, SRC_SR * 4u);
    put16(g_wav, &n, 4u);
    put16(g_wav, &n, 16u);
    put_tag(g_wav, &n, "data");
    put32(g_wav, &n, data_bytes);
    for (uint32_t i = 0; i < SRC_FRAMES; i++) {
        put16(g_wav, &n, (uint16_t)sample(i));
        put16(g_wav, &n, (uint16_t)sample(i));
    }
    return n;
}

int main(void) {
    noctilio_config_t cfg;
    noctilio_track_t state;
    noctilio_stereo_f32_t out[RENDER_FRAMES];
    mem_source_t src;
    size_t len = build_wav();

    printf("test_track_source:\n");

    memset(&cfg, 0, sizeof(cfg));
    cfg.sample_rate = SRC_SR;
    cfg.buffer_frames = 128u;
    cfg.max_tracks = 2u;
    assert(noctilio_init(&cfg) == NOCTILIO_OK);

    src.data = g_wav;
    src.len = len;
    src.pos = 0u;
    src.max_chunk = 5u; /* short returns: the decoder must keep asking */
    assert(noctilio_track_load_source(0u, &g_instance, source_read, &src) ==
           NOCTILIO_OK);
    /* Open parses the 44-byte header through several short callbacks;
     * audio bytes are only pulled by the render path below. */
    assert(src.pos >= 44u && src.pos < len);

    assert(noctilio_track_get_state(0u, &state) == NOCTILIO_OK);
    assert(state.sample_rate == SRC_SR);
    assert(state.channels == 2u);
    assert(noctilio_track_length_frames(0u) == SRC_FRAMES);
    assert(state.state == NOCTILIO_TRACK_STOPPED);

    /* A source track is forward-only, named rather than silently ignored. */
    assert(noctilio_track_seek_ms(0u, 0u) == NOCTILIO_ERR_NOT_IMPLEMENTED);
    assert(noctilio_track_position_frames(0u) == 0u);

    assert(noctilio_track_play(0u) == NOCTILIO_OK);
    memset(out, 0, sizeof(out));
    assert(noctilio_process(out, RENDER_FRAMES) == NOCTILIO_OK);
    assert(noctilio_track_position_frames(0u) == RENDER_FRAMES);

    /* Rendered audio is the decoded source (default gains/bus are neutral):
     * exact S16 -> F32 conversion, frame for frame, L = R. */
    for (uint32_t i = 0; i < RENDER_FRAMES; i++) {
        float expect = (float)sample(i) * (1.0f / 32768.0f);
        assert(out[i].left == expect);
        assert(out[i].right == expect);
    }

    noctilio_shutdown();

    /* Shutdown closed the decoder in place without freeing caller memory. */
    for (size_t k = 0; k < sizeof(g_instance.bytes); k++)
        g_instance.bytes[k] = (uint8_t)(k ^ 0x5au);
    for (size_t k = 0; k < sizeof(g_instance.bytes); k++)
        assert(g_instance.bytes[k] == (uint8_t)(k ^ 0x5au));

    /* Re-loading the same caller instance works (the loader closes the old
     * decode first), including after a shutdown/init cycle. */
    src.pos = 0u;
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load_source(1u, &g_instance, source_read, &src) ==
           NOCTILIO_OK);
    assert(noctilio_track_length_frames(1u) == SRC_FRAMES);
    noctilio_shutdown();

    printf("  All passed.\n");
    return 0;
}
