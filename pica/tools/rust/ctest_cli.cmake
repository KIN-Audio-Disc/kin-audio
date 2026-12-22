# CLI parity/golden row for the Rust pica packer (`picapack`).
#
# Runs the built binary with no Python runtime tool:
#   1. `--selftest` -> exit 0, "SELFTEST: all green"
#   2. `pack fixtures/master.sample.json` -> sha256 == the Python-parity golden
#   3. `check fixtures/master.sample.json OUT` -> exit 0, "OK"
#   4. `--budget 728 pack` -> exit 1, named "exceeds budget" refusal
#   5. the committed `fixtures/catalog.seed.pack` golden is unchanged
#      (676,908 B, sha256 a3b960ea...): the Rust packer cannot pack it yet
#      because the pinned lib-jpeg refuses the ten vendored progressive 4:4:4
#      JPEG masters (named gap, see tools/rust/README.md)
if(NOT EXISTS "${BIN}")
  message(FATAL_ERROR "picapack binary is missing at ${BIN}; build the Rust workspace first")
endif()

execute_process(
  COMMAND "${BIN}" --selftest
  RESULT_VARIABLE _selftest_rc
  OUTPUT_VARIABLE _selftest_out
  ERROR_VARIABLE _selftest_err)
if(NOT _selftest_rc EQUAL 0)
  message(FATAL_ERROR "picapack --selftest failed (${_selftest_rc}): ${_selftest_out} ${_selftest_err}")
endif()
if(NOT _selftest_out MATCHES "SELFTEST: all green")
  message(FATAL_ERROR "picapack --selftest did not report all green: ${_selftest_out}")
endif()
if(NOT _selftest_out MATCHES "SELFTEST art: GAP:")
  message(FATAL_ERROR "picapack --selftest no longer names the lib-jpeg gap: ${_selftest_out}")
endif()

set(_sample "${WORK_DIR}/rust-cli-sample.pica")
execute_process(
  COMMAND "${BIN}" pack "${SAMPLE_MASTER}" -o "${_sample}"
  RESULT_VARIABLE _pack_rc
  OUTPUT_VARIABLE _pack_out
  ERROR_VARIABLE _pack_err)
if(NOT _pack_rc EQUAL 0)
  message(FATAL_ERROR "picapack pack failed (${_pack_rc}): ${_pack_out} ${_pack_err}")
endif()
if(NOT EXISTS "${_sample}")
  message(FATAL_ERROR "picapack pack did not write ${_sample}")
endif()
file(SHA256 "${_sample}" _sample_sha)
if(NOT _sample_sha STREQUAL "${SAMPLE_PACK_SHA}")
  message(FATAL_ERROR "picapack pack sha256 ${_sample_sha} != golden ${SAMPLE_PACK_SHA}")
endif()

execute_process(
  COMMAND "${BIN}" check "${SAMPLE_MASTER}" "${_sample}"
  RESULT_VARIABLE _check_rc
  OUTPUT_VARIABLE _check_out
  ERROR_VARIABLE _check_err)
if(NOT _check_rc EQUAL 0)
  message(FATAL_ERROR "picapack check failed (${_check_rc}): ${_check_out} ${_check_err}")
endif()
if(NOT _check_out MATCHES "^picapack: OK: repack reproduces ")
  message(FATAL_ERROR "picapack check printed unexpected output: ${_check_out}")
endif()

execute_process(
  COMMAND "${BIN}" --budget 728 pack "${SAMPLE_MASTER}" -o "${WORK_DIR}/rust-cli-short.pica"
  RESULT_VARIABLE _short_rc
  OUTPUT_VARIABLE _short_out
  ERROR_VARIABLE _short_err)
if(NOT _short_rc EQUAL 1)
  message(FATAL_ERROR "picapack --budget 728 pack returned ${_short_rc}, want 1: ${_short_out} ${_short_err}")
endif()
if(NOT _short_err MATCHES "picapack: refused: pack 729 bytes exceeds budget 728 bytes")
  message(FATAL_ERROR "picapack budget refusal text moved: ${_short_err}")
endif()

file(SIZE "${SEED_PACK}" _seed_size)
file(SHA256 "${SEED_PACK}" _seed_sha)
if(NOT _seed_size EQUAL 676908)
  message(FATAL_ERROR "fixtures/catalog.seed.pack is ${_seed_size} B, want 676908")
endif()
if(NOT _seed_sha STREQUAL "a3b960ea810391a3520a70cfe535839f783cab0448122f60eb827ded7f62d70b")
  message(FATAL_ERROR "fixtures/catalog.seed.pack sha256 ${_seed_sha} moved")
endif()
