# CLI parity/golden row for the Rust catalog host tools.
#
# Runs the built `kin-catalog` binary without any Python runtime tool:
#   1. `validate` the committed canonical golden against its schema -> OK
#   2. `project` the golden fixture to a master + loss file -> OK + the two
#      documented losses (ART_SOURCE_REQUIRED, UNMAPPED_CREDIT_ROLE)
if(NOT EXISTS "${BIN}")
  message(FATAL_ERROR "kin-catalog binary is missing at ${BIN}; build the Rust workspace first")
endif()

execute_process(
  COMMAND "${BIN}" validate "${SCHEMA}" "${GOLDEN}"
  RESULT_VARIABLE _validate_rc
  OUTPUT_VARIABLE _validate_out
  ERROR_VARIABLE _validate_err)
if(NOT _validate_rc EQUAL 0)
  message(FATAL_ERROR "kin-catalog validate failed (${_validate_rc}): ${_validate_out} ${_validate_err}")
endif()
if(NOT _validate_out MATCHES "^OK ")
  message(FATAL_ERROR "kin-catalog validate printed unexpected output: ${_validate_out}")
endif()

set(_master "${WORK_DIR}/rust-cli-master.json")
set(_loss "${WORK_DIR}/rust-cli-losses.txt")
execute_process(
  COMMAND "${BIN}" project "${GOLDEN}" -o "${_master}" --loss-out "${_loss}"
  RESULT_VARIABLE _project_rc
  OUTPUT_VARIABLE _project_out
  ERROR_VARIABLE _project_err)
if(NOT _project_rc EQUAL 0)
  message(FATAL_ERROR "kin-catalog project failed (${_project_rc}): ${_project_out} ${_project_err}")
endif()
if(NOT _project_out MATCHES "^OK ")
  message(FATAL_ERROR "kin-catalog project printed unexpected output: ${_project_out}")
endif()
foreach(_expected IN ITEMS "LOSS ART_SOURCE_REQUIRED" "LOSS UNMAPPED_CREDIT_ROLE")
  string(FIND "${_project_out}" "${_expected}" _stdout_pos)
  if(_stdout_pos EQUAL -1)
    message(FATAL_ERROR "kin-catalog project stdout is missing '${_expected}': ${_project_out}")
  endif()
endforeach()
if(NOT EXISTS "${_master}" OR NOT EXISTS "${_loss}")
  message(FATAL_ERROR "kin-catalog project did not write its requested outputs")
endif()
file(READ "${_loss}" _loss_text)
foreach(_expected IN ITEMS "LOSS ART_SOURCE_REQUIRED" "LOSS UNMAPPED_CREDIT_ROLE")
  string(FIND "${_loss_text}" "${_expected}" _loss_pos)
  if(_loss_pos EQUAL -1)
    message(FATAL_ERROR "kin-catalog project loss file is missing '${_expected}': ${_loss_text}")
  endif()
endforeach()
