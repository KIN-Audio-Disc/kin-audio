# CLI parity/golden row for the Rust pica packer (`picapack`).
#
# Runs the built binary with no Python runtime tool:
#   1. `--selftest` -> exit 0, "SELFTEST: all green", no GAP line, and the
#      art lines proving all nine committed cover-ingest goldens (jpeg/png/webp
#      x 104/176/52) and all ten vendored JPEG masters
#   2. `pack fixtures/master.sample.json` -> sha256 == the Python-parity golden
#   3. `check fixtures/master.sample.json OUT` -> exit 0, "OK"
#   4. `--budget 728 pack` -> exit 1, named "exceeds budget" refusal
#   5. `pack fixtures/catalog.seed.jsonl` -> byte-identical to the committed
#      `fixtures/catalog.seed.pack` (676,908 B, sha256 a3b960ea...), and
#      `check` reproduces it: the JPEG cover masters decode bit-exact through
#      lib-jpeg 0.3.0's caller-owned scratch API
#   6. the committed `fixtures/catalog.seed.pack` golden is unchanged, and the
#      three committed JPEG cover-ingest goldens still hash to their pins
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
if(_selftest_out MATCHES "GAP")
  message(FATAL_ERROR "picapack --selftest still prints a GAP line: ${_selftest_out}")
endif()
if(NOT _selftest_out MATCHES "SELFTEST art: crop -> box -> RGB444 pipeline matches all 9 committed cover-ingest goldens")
  message(FATAL_ERROR "picapack --selftest no longer proves the nine cover-ingest goldens: ${_selftest_out}")
endif()
if(NOT _selftest_out MATCHES "SELFTEST art: all 10 vendored JPEG masters decode bit-exact")
  message(FATAL_ERROR "picapack --selftest no longer proves the vendored JPEG masters decode: ${_selftest_out}")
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

# The JPEG-cover pack path: the ten vendored progressive 4:4:4 masters decode
# through lib-jpeg's scratch API, so `pack catalog.seed.jsonl` now reproduces
# the committed seed pack byte for byte.
set(_seed_out "${WORK_DIR}/rust-cli-seed.pack")
execute_process(
  COMMAND "${BIN}" pack "${SEED_JSONL}" -o "${_seed_out}"
  RESULT_VARIABLE _seed_rc
  OUTPUT_VARIABLE _seed_pack_out
  ERROR_VARIABLE _seed_pack_err)
if(NOT _seed_rc EQUAL 0)
  message(FATAL_ERROR "picapack pack catalog.seed.jsonl failed (${_seed_rc}): ${_seed_pack_out} ${_seed_pack_err}")
endif()
if(NOT EXISTS "${_seed_out}")
  message(FATAL_ERROR "picapack pack did not write ${_seed_out}")
endif()
file(SIZE "${_seed_out}" _seed_out_size)
file(SHA256 "${_seed_out}" _seed_out_sha)
if(NOT _seed_out_size EQUAL 676908)
  message(FATAL_ERROR "packed catalog.seed.jsonl is ${_seed_out_size} B, want 676908")
endif()
if(NOT _seed_out_sha STREQUAL "${SEED_PACK_SHA}")
  message(FATAL_ERROR "packed catalog.seed.jsonl sha256 ${_seed_out_sha} != golden ${SEED_PACK_SHA}")
endif()
file(SHA256 "${SEED_PACK}" _seed_pack_sha)
if(NOT _seed_pack_sha STREQUAL _seed_out_sha)
  message(FATAL_ERROR "packed catalog.seed.jsonl is not byte-identical to fixtures/catalog.seed.pack")
endif()

execute_process(
  COMMAND "${BIN}" check "${SEED_JSONL}" "${SEED_PACK}"
  RESULT_VARIABLE _seed_check_rc
  OUTPUT_VARIABLE _seed_check_out
  ERROR_VARIABLE _seed_check_err)
if(NOT _seed_check_rc EQUAL 0)
  message(FATAL_ERROR "picapack check catalog.seed.jsonl failed (${_seed_check_rc}): ${_seed_check_out} ${_seed_check_err}")
endif()
if(NOT _seed_check_out MATCHES "^picapack: OK: repack reproduces ")
  message(FATAL_ERROR "picapack check printed unexpected output: ${_seed_check_out}")
endif()

# The three committed JPEG cover-ingest goldens still hash to their pins
# (COVER-INGEST.md); --selftest above re-derives them from the Rust decoder.
foreach(_pair
    "valid-sample-jpg.rgb444-104.bin|ed5d57c25c9f05edacb04d69b4691d2f8115ac526b830435d06003804c448edc"
    "valid-sample-jpg.rgb444-176.bin|2c9322ab67fb7cc18cca7aeb63dec93f6d70249711bb41f9760ee93098049656"
    "valid-sample-jpg.rgb222-52.bin|eadce4c26c43b305f109abd51f4b2986bde05253d012191e205d14dff94adb19")
  string(REPLACE "|" ";" _kv "${_pair}")
  list(GET _kv 0 _golden_name)
  list(GET _kv 1 _golden_sha)
  set(_golden_path "${GOLDEN_DIR}/${_golden_name}")
  if(NOT EXISTS "${_golden_path}")
    message(FATAL_ERROR "missing committed golden ${_golden_path}")
  endif()
  file(SHA256 "${_golden_path}" _got)
  if(NOT _got STREQUAL "${_golden_sha}")
    message(FATAL_ERROR "committed golden ${_golden_name} sha256 ${_got} != pin ${_golden_sha}")
  endif()
endforeach()
