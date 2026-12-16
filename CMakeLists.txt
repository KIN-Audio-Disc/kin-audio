# kin-audio — the repository-root gate.
#
# This repository is deliberately NOT one CMake project. Every engine is its own
# CMake root with its own presets, its own build tree and its own
# compile_commands.json (docs/REPO_TOPOLOGY.md; the header of each engine's
# CMakeLists.txt says "One CMake root => one compile_commands.json").
#
# So this root does NOT add_subdirectory() an engine. A superbuild would move
# CMAKE_SOURCE_DIR to this directory, and the engines that resolve paths against
# it would break — noctilio/tests/CMakeLists.txt alone does so in 18 places, and
# it is not this file's business to rewrite another engine's paths.
#
# What this root does instead is run the same per-engine triple that
# .github/workflows/gates.yml runs, so that ONE command at the repository root
# proves every engine:
#
#   cmake --preset host-debug
#   cmake --build --preset host-debug
#   ctest --preset host-tests
#
# Each engine keeps its own build directory (build/<preset>/ inside the engine,
# unchanged); nothing here is linked, installed, exported or consumed by a
# library. Adding an engine means adding one entry to KIN_ALL_ENGINES.
cmake_minimum_required(VERSION 3.24)

project(kin-audio LANGUAGES NONE)

# ── The lane ─────────────────────────────────────────────────────────────
# Only host-debug is wired at the root. noctilio names its test presets
# host-tests* rather than after their configure preset, so a second lane needs a
# second row in the map below; nothing has asked for one, and a half-wired lane
# that silently ran the wrong suite would be worse than no lane.
set(KIN_GATE_PRESET "host-debug" CACHE STRING
    "Configure/build preset run inside every engine")
if(NOT KIN_GATE_PRESET STREQUAL "host-debug")
  message(FATAL_ERROR
    "the root gate only wires the host-debug lane (got KIN_GATE_PRESET="
    "'${KIN_GATE_PRESET}'). Add the matching row to the test-preset map below "
    "before exposing another lane here.")
endif()

# ── The engines ──────────────────────────────────────────────────────────
# Order is the order the summaries print in, not a build dependency: the engines
# are independent roots, and each one builds the sibling source it needs itself
# (weaver compiles ../pica/src, morpho builds ../gyrfalcon).
#
# ONE authority. A normal (non-cache) variable cannot be overridden by a stale
# -D from an old build tree; everything below is derived from it.
# luscinia is specification-only at the migration commit: it has README.md and
# docs but no CMakePresets.json, so this gate cannot configure or test it. Its
# source is preserved; the gate names only engines it can prove.
set(KIN_ALL_ENGINES "noctilio;weaver;pica;catalog")
set(KIN_GATE_ENGINES "${KIN_ALL_ENGINES}" CACHE STRING
    "Engines the root gate configures, builds and tests (derived from KIN_ALL_ENGINES)")

# A cached list from before a new engine was added would silently green the
# root gate without that engine. Compare in BOTH directions against the authority
# and name the offending engine instead of trusting stale state.
foreach(_engine IN LISTS KIN_ALL_ENGINES)
  if(NOT _engine IN_LIST KIN_GATE_ENGINES)
    message(FATAL_ERROR
      "KIN_GATE_ENGINES is stale: '${_engine}' is missing from KIN_ALL_ENGINES. "
      "Remove the root build tree and reconfigure so the gate proves every engine.")
  endif()
endforeach()
foreach(_engine IN LISTS KIN_GATE_ENGINES)
  if(NOT _engine IN_LIST KIN_ALL_ENGINES)
    message(FATAL_ERROR
      "KIN_GATE_ENGINES is stale: '${_engine}' is not in KIN_ALL_ENGINES. "
      "Remove the root build tree and reconfigure so the gate does not prove a "
      "retired or unknown engine.")
  endif()
endforeach()

# engine -> the CTest preset that engine itself uses for this lane. Every engine
# but noctilio reuses its configure preset name; noctilio's suite has always been
# named host-tests (docs/CI.md §1). Derived from KIN_ALL_ENGINES: adding an engine
# means one edit, not a second list to forget.
foreach(_engine IN LISTS KIN_ALL_ENGINES)
  if(_engine STREQUAL "noctilio")
    set(_kin_test_preset_${_engine} host-tests)
  else()
    set(_kin_test_preset_${_engine} "${KIN_GATE_PRESET}")
  endif()
endforeach()

enable_testing()

foreach(_engine IN LISTS KIN_GATE_ENGINES)
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_engine}/CMakePresets.json")
    message(FATAL_ERROR
      "KIN_GATE_ENGINES names '${_engine}', but "
      "${CMAKE_CURRENT_SOURCE_DIR}/${_engine}/CMakePresets.json does not exist. "
      "A gate that cannot configure an engine it claims to gate is unproven.")
  endif()
  if(NOT DEFINED _kin_test_preset_${_engine})
    message(FATAL_ERROR
      "no CTest preset is mapped for '${_engine}' in the root gate; add "
      "_kin_test_preset_${_engine} above.")
  endif()

  # Configure + build, in the engine's own source directory so its own presets
  # are the ones read. ALL, and a custom target with no OUTPUT, so the gate
  # re-configures and re-builds on every invocation instead of trusting a stale
  # build tree.
  add_custom_target(${_engine}-gate ALL
    COMMAND ${CMAKE_COMMAND} --preset ${KIN_GATE_PRESET}
    COMMAND ${CMAKE_COMMAND} --build --preset ${KIN_GATE_PRESET}
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/${_engine}"
    COMMENT "kin-audio gate: ${_engine} (configure + build, ${KIN_GATE_PRESET})"
    VERBATIM)

  # One CTest entry per engine, running that engine's own suite in its own build
  # tree. A red engine fails this test by name, so the report says which engine
  # broke instead of "the gate failed". --no-tests=error is load-bearing: an
  # engine configured with its suite OFF reports zero tests and would otherwise
  # exit 0, greening this root gate without proving anything (§6 of
  # docs/TEST_SUITES.md). A skip is not a pass.
  add_test(NAME ${_engine}
    COMMAND ${CMAKE_CTEST_COMMAND} --preset ${_kin_test_preset_${_engine}}
            --output-on-failure --no-tests=error
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/${_engine}")
  set_tests_properties(${_engine} PROPERTIES LABELS "engine")
endforeach()
