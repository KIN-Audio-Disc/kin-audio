# CLI golden/refusal row for the Rust authoring path (`picauthor`).
#
# Runs the built binary with no Python runtime and no SQLite anywhere:
#   1. `--selftest` -> exit 0, "SELFTEST: all green", every named gate and the
#      golden/manifest/pipeline parity markers
#   2. `check` on the committed JSONL master -> exit 0, "check OK"
#   3. `pack fixtures/catalog.seed.jsonl` -> byte-identical to the committed
#      `fixtures/catalog.seed.pack` (676,908 B, sha256 a3b960ea...)
#   4. `manifest fixtures/catalog.seed.jsonl` -> byte-identical to the
#      committed `fixtures/catalog.assets.json` and to `fixtures/art/*`
#   5. `seed fixtures/discogs/kind-of-blue.json` -> `export` byte-identical to
#      `fixtures/master.seed.jsonl`
#   6. `seed-all` -> `prune` -> `attach` -> `export` reproduces the committed
#      `fixtures/catalog.seed.jsonl` byte for byte
#   7. `report` states the shipped audio total
#   8. the named refusals: `--db`, `migrate`, `.db`, `--online`, the budget
if(NOT EXISTS "${BIN}")
  message(FATAL_ERROR "picauthor binary is missing at ${BIN}; build the Rust workspace first")
endif()

# 1. Selftest.
execute_process(
  COMMAND "${BIN}" --selftest
  RESULT_VARIABLE _selftest_rc
  OUTPUT_VARIABLE _selftest_out
  ERROR_VARIABLE _selftest_err)
if(NOT _selftest_rc EQUAL 0)
  message(FATAL_ERROR "picauthor --selftest failed (${_selftest_rc}): ${_selftest_out} ${_selftest_err}")
endif()
if(NOT _selftest_out MATCHES "SELFTEST: all green")
  message(FATAL_ERROR "picauthor --selftest did not report all green: ${_selftest_out}")
endif()
foreach(_marker
    "catalog.seed.jsonl reproduces fixtures/catalog.seed.pack byte-identically"
    "manifest: reproduces fixtures/catalog.assets.json byte-identically"
    "pipeline: seed-all -> prune -> attach -> export reproduces fixtures/catalog.seed.jsonl"
    "duplicate ISRC"
    "outside the vocabulary"
    "rights shares"
    "ART_MISSING"
    "ART_DIGEST_MISMATCH"
    "cmd OK: pack")
  if(NOT _selftest_out MATCHES "${_marker}")
    message(FATAL_ERROR "picauthor --selftest no longer proves '${_marker}': ${_selftest_out}")
  endif()
endforeach()

# 2. check on the committed master.
execute_process(
  COMMAND "${BIN}" check --master "${SEED_JSONL}"
  RESULT_VARIABLE _check_rc
  OUTPUT_VARIABLE _check_out
  ERROR_VARIABLE _check_err)
if(NOT _check_rc EQUAL 0)
  message(FATAL_ERROR "picauthor check failed (${_check_rc}): ${_check_out} ${_check_err}")
endif()
if(NOT _check_out MATCHES "picauthor: check OK: master may pack")
  message(FATAL_ERROR "picauthor check printed unexpected output: ${_check_out}")
endif()

# 3. The golden pack over catalog.seed.jsonl.
set(_pack_out "${WORK_DIR}/picauthor-seed.pack")
execute_process(
  COMMAND "${BIN}" pack --master "${SEED_JSONL}" -o "${_pack_out}"
  RESULT_VARIABLE _pack_rc
  OUTPUT_VARIABLE _pack_stdout
  ERROR_VARIABLE _pack_err)
if(NOT _pack_rc EQUAL 0)
  message(FATAL_ERROR "picauthor pack catalog.seed.jsonl failed (${_pack_rc}): ${_pack_stdout} ${_pack_err}")
endif()
if(NOT EXISTS "${_pack_out}")
  message(FATAL_ERROR "picauthor pack did not write ${_pack_out}")
endif()
file(SIZE "${_pack_out}" _pack_size)
file(SHA256 "${_pack_out}" _pack_sha)
if(NOT _pack_size EQUAL 676908)
  message(FATAL_ERROR "picauthor packed catalog.seed.jsonl is ${_pack_size} B, want 676908")
endif()
if(NOT _pack_sha STREQUAL "${SEED_PACK_SHA}")
  message(FATAL_ERROR "picauthor packed catalog.seed.jsonl sha256 ${_pack_sha} != golden ${SEED_PACK_SHA}")
endif()
execute_process(
  COMMAND ${CMAKE_COMMAND} -E compare_files "${_pack_out}" "${SEED_PACK}"
  RESULT_VARIABLE _cmp_rc)
if(NOT _cmp_rc EQUAL 0)
  message(FATAL_ERROR "picauthor pack catalog.seed.jsonl is not byte-identical to fixtures/catalog.seed.pack")
endif()

# 4. The manifest and the art artefacts.
set(_manifest_out "${WORK_DIR}/picauthor-assets.json")
set(_art_out "${WORK_DIR}/picauthor-art")
execute_process(
  COMMAND "${BIN}" manifest --master "${SEED_JSONL}" --out "${_manifest_out}" --art-dir "${_art_out}"
  RESULT_VARIABLE _manifest_rc
  OUTPUT_VARIABLE _manifest_stdout
  ERROR_VARIABLE _manifest_err)
if(NOT _manifest_rc EQUAL 0)
  message(FATAL_ERROR "picauthor manifest failed (${_manifest_rc}): ${_manifest_stdout} ${_manifest_err}")
endif()
execute_process(
  COMMAND ${CMAKE_COMMAND} -E compare_files "${_manifest_out}" "${MANIFEST}"
  RESULT_VARIABLE _manifest_cmp)
if(NOT _manifest_cmp EQUAL 0)
  message(FATAL_ERROR "picauthor manifest is not byte-identical to fixtures/catalog.assets.json")
endif()
file(GLOB _committed_art "${ART_DIR}/*.rgb444")
foreach(_path IN LISTS _committed_art)
  get_filename_component(_name "${_path}" NAME)
  if(NOT EXISTS "${_art_out}/${_name}")
    message(FATAL_ERROR "picauthor manifest did not publish art/${_name}")
  endif()
  execute_process(
    COMMAND ${CMAKE_COMMAND} -E compare_files "${_art_out}/${_name}" "${_path}"
    RESULT_VARIABLE _art_cmp)
  if(NOT _art_cmp EQUAL 0)
    message(FATAL_ERROR "published art/${_name} differs from fixtures/art/${_name}")
  endif()
endforeach()

# 5. seed -> export == fixtures/master.seed.jsonl.
set(_one_master "${WORK_DIR}/picauthor-one.jsonl")
set(_one_export "${WORK_DIR}/picauthor-one.export.jsonl")
execute_process(
  COMMAND "${BIN}" seed "${FIXTURE}" --master "${_one_master}"
  RESULT_VARIABLE _seed_rc
  OUTPUT_VARIABLE _seed_out
  ERROR_VARIABLE _seed_err)
if(NOT _seed_rc EQUAL 0)
  message(FATAL_ERROR "picauthor seed failed (${_seed_rc}): ${_seed_out} ${_seed_err}")
endif()
execute_process(
  COMMAND "${BIN}" export --master "${_one_master}" -o "${_one_export}"
  RESULT_VARIABLE _export_rc
  OUTPUT_VARIABLE _export_out
  ERROR_VARIABLE _export_err)
if(NOT _export_rc EQUAL 0)
  message(FATAL_ERROR "picauthor export failed (${_export_rc}): ${_export_out} ${_export_err}")
endif()
execute_process(
  COMMAND ${CMAKE_COMMAND} -E compare_files "${_one_export}" "${SEED_MASTER}"
  RESULT_VARIABLE _seed_cmp)
if(NOT _seed_cmp EQUAL 0)
  message(FATAL_ERROR "picauthor seed -> export is not byte-identical to fixtures/master.seed.jsonl")
endif()

# 6. The full catalog pipeline reproduces fixtures/catalog.seed.jsonl.
set(_full_master "${WORK_DIR}/picauthor-full.jsonl")
set(_full_export "${WORK_DIR}/picauthor-full.export.jsonl")
execute_process(
  COMMAND "${BIN}" seed-all --dir "${DISCOGS_DIR}" --master "${_full_master}"
  RESULT_VARIABLE _all_rc
  OUTPUT_VARIABLE _all_out
  ERROR_VARIABLE _all_err)
if(NOT _all_rc EQUAL 0)
  message(FATAL_ERROR "picauthor seed-all failed (${_all_rc}): ${_all_out} ${_all_err}")
endif()
execute_process(
  COMMAND "${BIN}" prune --master "${_full_master}" --selection "${SELECTION}"
  RESULT_VARIABLE _prune_rc
  OUTPUT_VARIABLE _prune_out
  ERROR_VARIABLE _prune_err)
if(NOT _prune_rc EQUAL 0)
  message(FATAL_ERROR "picauthor prune failed (${_prune_rc}): ${_prune_out} ${_prune_err}")
endif()
execute_process(
  COMMAND "${BIN}" attach --master "${_full_master}"
  RESULT_VARIABLE _attach_rc
  OUTPUT_VARIABLE _attach_out
  ERROR_VARIABLE _attach_err)
if(NOT _attach_rc EQUAL 0)
  message(FATAL_ERROR "picauthor attach failed (${_attach_rc}): ${_attach_out} ${_attach_err}")
endif()
execute_process(
  COMMAND "${BIN}" export --master "${_full_master}" -o "${_full_export}"
  RESULT_VARIABLE _full_export_rc
  OUTPUT_VARIABLE _full_export_out
  ERROR_VARIABLE _full_export_err)
if(NOT _full_export_rc EQUAL 0)
  message(FATAL_ERROR "picauthor export (pipeline) failed (${_full_export_rc}): ${_full_export_out} ${_full_export_err}")
endif()
execute_process(
  COMMAND ${CMAKE_COMMAND} -E compare_files "${_full_export}" "${SEED_JSONL}"
  RESULT_VARIABLE _pipeline_cmp)
if(NOT _pipeline_cmp EQUAL 0)
  message(FATAL_ERROR "picauthor pipeline export is not byte-identical to fixtures/catalog.seed.jsonl")
endif()

# 7. report.
execute_process(
  COMMAND "${BIN}" report --master "${SEED_JSONL}"
  RESULT_VARIABLE _report_rc
  OUTPUT_VARIABLE _report_out
  ERROR_VARIABLE _report_err)
if(NOT _report_rc EQUAL 0)
  message(FATAL_ERROR "picauthor report failed (${_report_rc}): ${_report_out} ${_report_err}")
endif()
if(NOT _report_out MATCHES "audio: 10 of 10 recordings carry audio, 56683742 B")
  message(FATAL_ERROR "picauthor report printed unexpected totals: ${_report_out}")
endif()

# 8. The named refusals.
execute_process(
  COMMAND "${BIN}" --db master.db check
  RESULT_VARIABLE _db_rc
  OUTPUT_VARIABLE _db_out
  ERROR_VARIABLE _db_err)
if(NOT _db_rc EQUAL 2)
  message(FATAL_ERROR "picauthor --db returned ${_db_rc}, want 2: ${_db_out} ${_db_err}")
endif()
if(NOT _db_err MATCHES "--db is gone")
  message(FATAL_ERROR "picauthor --db refusal text moved: ${_db_err}")
endif()

execute_process(
  COMMAND "${BIN}" migrate
  RESULT_VARIABLE _migrate_rc
  OUTPUT_VARIABLE _migrate_out
  ERROR_VARIABLE _migrate_err)
if(NOT _migrate_rc EQUAL 2)
  message(FATAL_ERROR "picauthor migrate returned ${_migrate_rc}, want 2: ${_migrate_out} ${_migrate_err}")
endif()
if(NOT _migrate_err MATCHES "migrate is gone")
  message(FATAL_ERROR "picauthor migrate refusal text moved: ${_migrate_err}")
endif()

execute_process(
  COMMAND "${BIN}" check --master "${WORK_DIR}/master.db"
  RESULT_VARIABLE _sqlite_rc
  OUTPUT_VARIABLE _sqlite_out
  ERROR_VARIABLE _sqlite_err)
if(NOT _sqlite_rc EQUAL 1)
  message(FATAL_ERROR "picauthor .db master returned ${_sqlite_rc}, want 1: ${_sqlite_out} ${_sqlite_err}")
endif()
if(NOT _sqlite_err MATCHES "SQLite masters")
  message(FATAL_ERROR "picauthor .db refusal text moved: ${_sqlite_err}")
endif()

execute_process(
  COMMAND "${BIN}" seed-all --online
  RESULT_VARIABLE _online_rc
  OUTPUT_VARIABLE _online_out
  ERROR_VARIABLE _online_err)
if(NOT _online_rc EQUAL 2)
  message(FATAL_ERROR "picauthor --online returned ${_online_rc}, want 2: ${_online_out} ${_online_err}")
endif()
if(NOT _online_err MATCHES "--online is gone")
  message(FATAL_ERROR "picauthor --online refusal text moved: ${_online_err}")
endif()

execute_process(
  COMMAND "${BIN}" pack --master "${SEED_JSONL}" -o "${WORK_DIR}/picauthor-short.pack" --budget 100
  RESULT_VARIABLE _short_rc
  OUTPUT_VARIABLE _short_out
  ERROR_VARIABLE _short_err)
if(NOT _short_rc EQUAL 1)
  message(FATAL_ERROR "picauthor --budget 100 returned ${_short_rc}, want 1: ${_short_out} ${_short_err}")
endif()
if(NOT _short_err MATCHES "exceeds budget 100 bytes")
  message(FATAL_ERROR "picauthor budget refusal text moved: ${_short_err}")
endif()

# 9. art-publish emits the committed art section.
execute_process(
  COMMAND "${BIN}" art-publish --master "${SEED_JSONL}" --no-write --json
  RESULT_VARIABLE _art_rc
  OUTPUT_VARIABLE _art_stdout
  ERROR_VARIABLE _art_err)
if(NOT _art_rc EQUAL 0)
  message(FATAL_ERROR "picauthor art-publish failed (${_art_rc}): ${_art_stdout} ${_art_err}")
endif()
if(NOT _art_stdout MATCHES "\"kind\": \"MEDALLION\"")
  message(FATAL_ERROR "picauthor art-publish --json lacks a MEDALLION entry: ${_art_stdout}")
endif()
