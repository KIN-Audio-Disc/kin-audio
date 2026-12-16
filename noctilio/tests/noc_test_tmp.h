/**
 * @file noc_test_tmp.h
 * @brief Per-process temp paths for the test suite.
 *
 * WHY THIS EXISTS: the suite wrote fixed /tmp paths (e.g.
 * /tmp/noctilio_proc_xf0.wav). Two gate runs that overlap — a second `ctest`
 * in the same checkout, or the parallel bench lane — then write the same
 * file while the other is reading it, and the reader decodes a truncated
 * WAV. Reproduced 2026-10: with three copies of test_track_pitch running at
 * once, two aborted — one at `noctilio_track_load(...) == NOCTILIO_OK`, one
 * at the pitch-frequency band (the load succeeded on a half-written file,
 * so the measurement was garbage). Neither failure says "collision"; both
 * look like engine bugs.
 *
 * Suffix every temp path with the pid so concurrent runs cannot collide.
 */

#ifndef NOCTILIO_TEST_NOC_TMP_H
#define NOCTILIO_TEST_NOC_TMP_H

#include <stdio.h>
#include <unistd.h>

/* Writes "<dir>/noc_<name>_<pid>" into buf. `name` must be a plain file
 * stem (no '/'); callers pass things like "proc_xf0.wav". */
static inline void noc_tmp_path(char *buf, size_t cap, const char *name) {
  snprintf(buf, cap, "/tmp/noc_%s_%ld", name, (long)getpid());
}

#endif /* NOCTILIO_TEST_NOC_TMP_H */
