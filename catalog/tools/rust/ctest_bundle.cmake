# CLI row for the `.kin` bundle tool (`kin-bundle`).
#
# Runs the built binary over the committed fixture bundle:
#   1. `pack` twice -> the two `.kin` files are byte-identical (determinism)
#   2. `unpack` -> the extracted tree equals the fixture file for file
#   3. `pack` the extracted tree -> byte-identical to the first `.kin`
#   4. `inspect --json` -> header/manifest/index metadata without payload reads
#   5. `verify` -> OK (full CRC/SHA-256 verification)
if(NOT EXISTS "${BIN}")
  message(FATAL_ERROR "kin-bundle binary is missing at ${BIN}; build the Rust workspace first")
endif()
if(NOT IS_DIRECTORY "${BUNDLE}")
  message(FATAL_ERROR "fixture bundle is missing at ${BUNDLE}")
endif()

set(_work "${WORK_DIR}/bundle-tool-cli")
file(REMOVE_RECURSE "${_work}")
file(MAKE_DIRECTORY "${_work}")

foreach(_round IN ITEMS first second)
  execute_process(
    COMMAND "${BIN}" pack "${BUNDLE}" -o "${_work}/${_round}.kin"
    RESULT_VARIABLE _pack_rc
    OUTPUT_VARIABLE _pack_out
    ERROR_VARIABLE _pack_err)
  if(NOT _pack_rc EQUAL 0)
    message(FATAL_ERROR "kin-bundle pack (${_round}) failed (${_pack_rc}): ${_pack_out} ${_pack_err}")
  endif()
  if(NOT _pack_out MATCHES "^OK ")
    message(FATAL_ERROR "kin-bundle pack printed unexpected output: ${_pack_out}")
  endif()
endforeach()
file(SHA256 "${_work}/first.kin" _first_sha)
file(SHA256 "${_work}/second.kin" _second_sha)
if(NOT _first_sha STREQUAL _second_sha)
  message(FATAL_ERROR "kin-bundle pack is not deterministic: ${_first_sha} != ${_second_sha}")
endif()

execute_process(
  COMMAND "${BIN}" unpack "${_work}/first.kin" -d "${_work}/out"
  RESULT_VARIABLE _unpack_rc
  OUTPUT_VARIABLE _unpack_out
  ERROR_VARIABLE _unpack_err)
if(NOT _unpack_rc EQUAL 0)
  message(FATAL_ERROR "kin-bundle unpack failed (${_unpack_rc}): ${_unpack_out} ${_unpack_err}")
endif()
if(NOT _unpack_out MATCHES "^OK ")
  message(FATAL_ERROR "kin-bundle unpack printed unexpected output: ${_unpack_out}")
endif()

execute_process(
  COMMAND "${BIN}" pack "${_work}/out" -o "${_work}/repacked.kin"
  RESULT_VARIABLE _repack_rc
  OUTPUT_VARIABLE _repack_out
  ERROR_VARIABLE _repack_err)
if(NOT _repack_rc EQUAL 0)
  message(FATAL_ERROR "kin-bundle repack failed (${_repack_rc}): ${_repack_out} ${_repack_err}")
endif()
file(SHA256 "${_work}/repacked.kin" _repack_sha)
if(NOT _first_sha STREQUAL _repack_sha)
  message(FATAL_ERROR "repacked unpacked tree differs: ${_first_sha} != ${_repack_sha}")
endif()

file(GLOB_RECURSE _expected LIST_DIRECTORIES false "${BUNDLE}/*")
file(GLOB_RECURSE _actual LIST_DIRECTORIES false "${_work}/out/*")
list(LENGTH _expected _expected_len)
list(LENGTH _actual _actual_len)
if(NOT _expected_len EQUAL _actual_len)
  message(FATAL_ERROR "unpacked file count ${_actual_len} differs from fixture ${_expected_len}")
endif()
foreach(_source IN LISTS _expected)
  file(RELATIVE_PATH _relative "${BUNDLE}" "${_source}")
  set(_target "${_work}/out/${_relative}")
  if(NOT EXISTS "${_target}")
    message(FATAL_ERROR "unpack is missing ${_relative}")
  endif()
  file(SHA256 "${_source}" _source_sha)
  file(SHA256 "${_target}" _target_sha)
  if(NOT _source_sha STREQUAL _target_sha)
    message(FATAL_ERROR "unpacked ${_relative} differs: ${_source_sha} != ${_target_sha}")
  endif()
endforeach()

execute_process(
  COMMAND "${BIN}" inspect "${_work}/first.kin" --json
  RESULT_VARIABLE _inspect_rc
  OUTPUT_VARIABLE _inspect_out
  ERROR_VARIABLE _inspect_err)
if(NOT _inspect_rc EQUAL 0)
  message(FATAL_ERROR "kin-bundle inspect --json failed (${_inspect_rc}): ${_inspect_out} ${_inspect_err}")
endif()
string(JSON _entry_count GET "${_inspect_out}" header entry_count)
if(NOT _entry_count EQUAL 8)
  message(FATAL_ERROR "inspect entry_count expected 8, got ${_entry_count}")
endif()
string(JSON _manifest_schema GET "${_inspect_out}" manifest schema)
if(NOT _manifest_schema STREQUAL "kin-bundle/1")
  message(FATAL_ERROR "inspect manifest schema expected kin-bundle/1, got ${_manifest_schema}")
endif()
string(JSON _index_count LENGTH "${_inspect_out}" index)
if(NOT _index_count EQUAL 8)
  message(FATAL_ERROR "inspect index expected 8 records, got ${_index_count}")
endif()

execute_process(
  COMMAND "${BIN}" inspect "${_work}/first.kin"
  RESULT_VARIABLE _text_rc
  OUTPUT_VARIABLE _text_out
  ERROR_VARIABLE _text_err)
if(NOT _text_rc EQUAL 0)
  message(FATAL_ERROR "kin-bundle inspect failed (${_text_rc}): ${_text_out} ${_text_err}")
endif()
foreach(_needle IN ITEMS "version: 1" "manifest:" "entries:" "index:")
  string(FIND "${_text_out}" "${_needle}" _position)
  if(_position EQUAL -1)
    message(FATAL_ERROR "kin-bundle inspect text output is missing '${_needle}': ${_text_out}")
  endif()
endforeach()

execute_process(
  COMMAND "${BIN}" verify "${_work}/first.kin"
  RESULT_VARIABLE _verify_rc
  OUTPUT_VARIABLE _verify_out
  ERROR_VARIABLE _verify_err)
if(NOT _verify_rc EQUAL 0)
  message(FATAL_ERROR "kin-bundle verify failed (${_verify_rc}): ${_verify_out} ${_verify_err}")
endif()
if(NOT _verify_out MATCHES "^OK ")
  message(FATAL_ERROR "kin-bundle verify printed unexpected output: ${_verify_out}")
endif()
