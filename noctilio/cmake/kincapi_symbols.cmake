# kincapi_symbols.cmake — symbol-level proof of the lib-mp3 shim.
#
# Run from the opt-in `kincapi-shim` lane (noctilio/CMakeLists.txt). The
# runtime CTest (`test_mp3_kincapi`) proves the shim decodes correctly; this
# check proves it does so by DELEGATION, not by growing a second decoder in
# kin-audio:
#
#   required undefined symbols: lib_mp3_open/read/get_info/close
#   forbidden:                  mp3dec_* (vendored minimp3), malloc/calloc/
#                               realloc/free (the device path has no heap)
#
# Both directions are checked; an empty/unparseable nm result fails rather
# than silently "passing" the negative half.

if(NOT EXISTS "${SHIM_ARCHIVE}")
  message(FATAL_ERROR "kincapi-symbols: shim archive not found: ${SHIM_ARCHIVE}")
endif()
if(NOT NM)
  message(FATAL_ERROR "kincapi-symbols: no nm program was provided — the symbol check cannot be skipped")
endif()

execute_process(COMMAND "${NM}" -u "${SHIM_ARCHIVE}"
                OUTPUT_VARIABLE _out RESULT_VARIABLE _rc ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "kincapi-symbols: ${NM} -u failed (${_rc}): ${_err}")
endif()

string(REPLACE "\r\n" "\n" _out "${_out}")
if(NOT _out MATCHES "mp3_kincapi\\.c\\.o")
  message(FATAL_ERROR "kincapi-symbols: nm did not name mp3_kincapi.c.o — the scan is not seeing the shim object")
endif()

string(REPLACE "\n" ";" _lines "${_out}")
set(_seen "")
foreach(_line IN LISTS _lines)
  string(STRIP "${_line}" _t)
  if(_t MATCHES "^(U[ \t]+)?_?([A-Za-z_][A-Za-z0-9_]*)$")
    list(APPEND _seen "${CMAKE_MATCH_2}")
  endif()
endforeach()

# Anti-vacuity: a shim that delegates must reference the facade at least four
# times. Zero parsed symbols means the regex or nm dialect changed.
list(LENGTH _seen _count)
if(_count LESS 4)
  message(FATAL_ERROR "kincapi-symbols: only ${_count} undefined symbol(s) parsed; the scan is blind")
endif()

foreach(_need lib_mp3_open lib_mp3_read lib_mp3_get_info lib_mp3_close)
  list(FIND _seen "${_need}" _i)
  if(_i EQUAL -1)
    string(REPLACE ";" ", " _pretty "${_seen}")
    message(FATAL_ERROR "kincapi-symbols: ${_need} is not an undefined symbol of the shim (parsed: ${_pretty}) — it is not delegating to lib-mp3")
  endif()
endforeach()

foreach(_line IN LISTS _lines)
  string(STRIP "${_line}" _t)
  if(_t MATCHES "mp3dec_[A-Za-z0-9_]*")
    message(FATAL_ERROR "kincapi-symbols: vendored minimp3 symbol in the shim archive: ${_t}")
  endif()
endforeach()

foreach(_bad malloc calloc realloc free)
  list(FIND _seen "${_bad}" _i)
  if(NOT _i EQUAL -1)
    message(FATAL_ERROR "kincapi-symbols: shim references ${_bad} — the MP3 device path must not allocate")
  endif()
endforeach()

message(STATUS "kincapi-symbols: ${_count} undefined symbol(s); lib_mp3_open/read/get_info/close present, no mp3dec_*, no allocator — shim delegates to libkincapi.a")
