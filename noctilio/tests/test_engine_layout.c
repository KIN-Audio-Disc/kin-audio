/**
 * @file test_engine_layout.c
 * @brief Layout gate for the engine singleton `g_noc` (ARMOR phase).
 *
 * The memory-reclamation change will move the two pitch spill rings out of
 * `noc_engine_t` into caller-owned storage. Today they are 99% of `g_noc`:
 * 2 * 2048 stereo frames (32,768 B) plus 3072 stereo frames (24,576 B).
 * This test pins the HOST layout of every field that move depends on, so a
 * silent change to a ring size, a track count or a field order is a loud
 * failure here rather than a quiet change in a footprint number.
 *
 * HOST vs DEVICE: these are host sizeof/offsetof values. The device
 * (cortex-m55 -Os MVE) `g_noc` size differs by a few dozen bytes and is
 * measured independently by tests/test_size_budget.cmake via
 * arm-none-eabi-nm; this test never asserts a device number.
 *
 * Machine-readable lines at the end are consumed by the size-budget gate:
 *   NOC_LAYOUT_PITCH_SPILL_BYTES=<bytes>
 *   NOC_LAYOUT_BUS_PITCH_SPILL_BYTES=<bytes>
 *   NOC_LAYOUT_SPILL_BYTES=<bytes>   (sum of the two — counted once)
 *   NOC_LAYOUT_ENGINE_BYTES=<bytes>  (host sizeof(noc_engine_t))
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio_internal.h"

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

static void print_field(const char *name, size_t offset, size_t bytes) {
    printf("  %-24s %8zu %8zu\n", name, offset, bytes);
}

int main(void) {
    const size_t pitch_spill_bytes = sizeof(g_noc.pitch_spill);
    const size_t bus_spill_bytes = sizeof(g_noc.bus_pitch_spill);
    const size_t spill_bytes = pitch_spill_bytes + bus_spill_bytes;
    const uintptr_t engine_base = (uintptr_t)&g_noc;
    const uintptr_t engine_end = engine_base + sizeof(g_noc);

    printf("test_engine_layout: host layout of g_noc (ARMOR pin)\n");
    printf("  %-24s %8s %8s\n", "field", "offset", "bytes");

    print_field("noc_engine_t", 0, sizeof(g_noc));
    print_field("config", offsetof(noc_engine_t, config), sizeof(g_noc.config));
    print_field("bus", offsetof(noc_engine_t, bus), sizeof(g_noc.bus));
    print_field("tracks", offsetof(noc_engine_t, tracks), sizeof(g_noc.tracks));
    print_field("codec_ctx", offsetof(noc_engine_t, codec_ctx), sizeof(g_noc.codec_ctx));
    print_field("tape", offsetof(noc_engine_t, tape), sizeof(g_noc.tape));
    print_field("bus_tape", offsetof(noc_engine_t, bus_tape), sizeof(g_noc.bus_tape));
    print_field("pitch", offsetof(noc_engine_t, pitch), sizeof(g_noc.pitch));
    print_field("bus_pitch", offsetof(noc_engine_t, bus_pitch), sizeof(g_noc.bus_pitch));
    print_field("pitch_spill", offsetof(noc_engine_t, pitch_spill), pitch_spill_bytes);
    print_field("pitch_spill_n", offsetof(noc_engine_t, pitch_spill_n),
                sizeof(g_noc.pitch_spill_n));
    print_field("bus_pitch_spill", offsetof(noc_engine_t, bus_pitch_spill),
                bus_spill_bytes);
    print_field("bus_pitch_spill_n", offsetof(noc_engine_t, bus_pitch_spill_n),
                sizeof(g_noc.bus_pitch_spill_n));
    print_field("mix_buf_a", offsetof(noc_engine_t, mix_buf_a),
                sizeof(g_noc.mix_buf_a));
    print_field("mix_buf_b", offsetof(noc_engine_t, mix_buf_b),
                sizeof(g_noc.mix_buf_b));
    print_field("bus_tape_buf", offsetof(noc_engine_t, bus_tape_buf),
                sizeof(g_noc.bus_tape_buf));
    print_field("pitch_tmp", offsetof(noc_engine_t, pitch_tmp),
                sizeof(g_noc.pitch_tmp));

    /* Host layout constants. A device-space size must never appear here. */
    assert(sizeof(noctilio_stereo_f32_t) == 8u);
    assert(NOCTILIO_MAX_TRACKS == 2);
    assert(NOC_PITCH_TRACK_SPILL == 2048);
    assert(NOC_PITCH_BUS_SPILL == 3072);

    /* The counts and the storage they imply. Both a macro edit and a type
     * edit are caught: the derived equality alone would follow either. */
    assert(pitch_spill_bytes ==
           (size_t)NOCTILIO_MAX_TRACKS * NOC_PITCH_TRACK_SPILL *
               sizeof(noctilio_stereo_f32_t));
    assert(bus_spill_bytes ==
           (size_t)NOC_PITCH_BUS_SPILL * sizeof(noctilio_stereo_f32_t));
    assert(pitch_spill_bytes == 32768u);
    assert(bus_spill_bytes == 24576u);
    assert(spill_bytes == 57344u);

    /* Significant field offsets and widths. */
    assert(sizeof(g_noc) == 57872u);
    assert(offsetof(noc_engine_t, tracks) == 136u);
    assert(sizeof(g_noc.tracks) == 80u);
    assert(offsetof(noc_engine_t, codec_ctx) == 216u);
    assert(sizeof(g_noc.codec_ctx) == 16u);
    assert(offsetof(noc_engine_t, tape) == 232u);
    assert(sizeof(g_noc.tape) == 128u);
    assert(offsetof(noc_engine_t, pitch) == 424u);
    assert(sizeof(g_noc.pitch) == 16u);
    assert(offsetof(noc_engine_t, pitch_spill) == 448u);
    assert(offsetof(noc_engine_t, bus_pitch_spill) == 33220u);

    /* The rings must really be inside g_noc for the current budget rule to
     * count them through static RAM. A move that leaves one behind must be
     * reflected in the layout pin above, not silently reclassified. */
    assert(engine_base <= (uintptr_t)g_noc.pitch_spill);
    assert((uintptr_t)g_noc.pitch_spill + pitch_spill_bytes <= engine_end);
    assert(engine_base <= (uintptr_t)g_noc.bus_pitch_spill);
    assert((uintptr_t)g_noc.bus_pitch_spill + bus_spill_bytes <= engine_end);

    printf("NOC_LAYOUT_PITCH_SPILL_BYTES=%zu\n", pitch_spill_bytes);
    printf("NOC_LAYOUT_BUS_PITCH_SPILL_BYTES=%zu\n", bus_spill_bytes);
    printf("NOC_LAYOUT_SPILL_BYTES=%zu\n", spill_bytes);
    printf("NOC_LAYOUT_ENGINE_BYTES=%zu\n", sizeof(g_noc));
    printf("test_engine_layout: OK (host layout pinned)\n");
    return 0;
}
