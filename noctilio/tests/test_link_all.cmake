# Noctilio — CTest wrapper for the link-all source-set gate (worklist 0.4).
#
# The heavy half of the gate is the noc_link_all target: it compiles the
# library's source list into a SHARED library with undefined symbols treated
# as errors, so a source list that cannot link fails during `cmake --build`.
# This script is the cheap half, run inside CTest: re-glob src/ and compare it
# against the list the build was configured with, so a file that lands in the
# tree without a build entry is a named test failure rather than an
# `undefined symbol` three commits later.
#
# Inputs (all set by tests/CMakeLists.txt):
#   SRC_DIR        absolute path to noctilio/src
#   LIB_SOURCES    file containing the configured source list, one per line

if(NOT EXISTS "${LIB_SOURCES}")
    message(FATAL_ERROR "link-all gate: source list ${LIB_SOURCES} missing "
                        "(re-run the CMake configure)")
endif()

file(STRINGS "${LIB_SOURCES}" _sources)

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/link_all_check.cmake")
noc_link_all_check("${SRC_DIR}" ${_sources})

message(STATUS "LINK_ALL_OK")
