# pica — the kin-engines music-catalog format v3 library.
#
# Fixed core + skippable ID3-style frames, a no-heap no-float reader over a
# caller-supplied block-device vtable, and a deterministic host packer.
# Frozen wire: docs/CATALOG.md.
cmake_minimum_required(VERSION 3.20)

if(NOT DEFINED CMAKE_C_COMPILER)
  find_program(PICA_CLANG clang)
  if(PICA_CLANG)
    set(CMAKE_C_COMPILER "${PICA_CLANG}" CACHE FILEPATH "C compiler" FORCE)
  endif()
endif()

project(pica VERSION 3.0.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Freestanding, no float (guarded by -Werror=float-conversion), warnings are
# errors — same posture as the sibling engines.
add_compile_options(-Wall -Wextra -Werror -ffreestanding -fno-builtin -Werror=float-conversion)

option(PICA_SANITIZE "Enable ASan + UBSan on host builds" OFF)
if(PICA_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer
                      -fno-sanitize-recover=undefined)
  add_link_options(-fsanitize=address,undefined)
endif()

# Switchable so a cross configure never links a host-only binary; default ON.
# The convention (and why) lives in ONE place: docs/TEST_SUITES.md.
option(PICA_BUILD_TESTS "Build CTest suite" ON)

add_library(pica STATIC
  src/catalog.c
  src/mem.c
  src/reader.c
  src/art.c
  src/audio.c
)
target_include_directories(pica PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)

if(PICA_BUILD_TESTS)
  enable_testing()

  add_executable(pica-test-reader tests/test_reader.c)
  target_link_libraries(pica-test-reader PRIVATE pica)
  add_test(NAME reader-core COMMAND pica-test-reader)

  # Near-UINT32_MAX arithmetic: a bounded vtable with UINT32_MAX capacity
  # must never be asked for a wrapped address by catalog/reader/art checks.
  add_executable(pica-test-bounds tests/test_bounds.c)
  target_link_libraries(pica-test-bounds PRIVATE pica)
  add_test(NAME bounds-overflow COMMAND pica-test-bounds)

  add_executable(pica-test-frames tests/test_frames.c)
  target_link_libraries(pica-test-frames PRIVATE pica)
  add_test(NAME forward-frames COMMAND pica-test-frames)

  # Release art: the accessor's four outcomes (copy, size query, cap too small,
  # refuse), the two sizes, and the three refusals named in the header contract.
  add_executable(pica-test-art tests/test_art.c)
  target_link_libraries(pica-test-art PRIVATE pica)
  add_test(NAME test_art COMMAND pica-test-art)

  # AUDIO (CATALOG.md §7.6, §14): the frame's 14 bytes, the fields in order, the
  # accessor's OK / MISSING / CRC / BOUNDS / ARG outcomes, and the rule that
  # every refusal writes not one byte of the caller's struct.
  add_executable(pica-test-audio tests/test_audio.c)
  target_link_libraries(pica-test-audio PRIVATE pica)
  add_test(NAME test_audio COMMAND pica-test-audio)

  # Purity: no heap/RNG/clock/libm/stdio symbol, no float in src/ or include/.
  # Runs on both presets; sanitizer instrumentation is the one allowed class.
  add_test(NAME library-purity
    COMMAND ${CMAKE_COMMAND}
      -DNM=${CMAKE_NM}
      -DARCHIVE=$<TARGET_FILE:pica>
      -DSRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}/src
      -DINC_DIR=${CMAKE_CURRENT_SOURCE_DIR}/include
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_purity.cmake)

  # Cargo is required: the Rust workspace (tools/rust, linking the sibling
  # kin-lib rlibs) is the gate row — the packer (`picapack`) AND the JSONL
  # authoring path (`picauthor`) are Rust, with no Python runtime and no
  # Pillow oracle anywhere in the pica gate. The workspace keeps its build
  # output under pica/build/rust through tools/rust/.cargo/config.toml.
  find_program(CARGO NAMES cargo REQUIRED)
  set(KIN_PICAPACK_BIN "${CMAKE_CURRENT_SOURCE_DIR}/build/rust/debug/picapack")
  set(KIN_PICAUTHOR_BIN "${CMAKE_CURRENT_SOURCE_DIR}/build/rust/debug/picauthor")

  # ONE build authority for the CLI binaries: `cmake --build --preset host-debug`
  # builds both bins here, before the CLI rows need them, instead of relying on
  # `cargo test --locked`'s compile side effect.
  add_custom_target(pica-rust-build ALL
    COMMAND ${CARGO} build --locked --bins
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/tools/rust
    COMMENT "Building the picapack and picauthor CLI binaries (cargo build --locked --bins)"
    VERBATIM)

  # Rust workspace: unit/integration tests over kin-lib rlibs (the packer, the
  # cover-ingest contract, the JSONL authoring path, the art manifest) and the
  # committed goldens.
  add_test(NAME pica-rust
    COMMAND ${CARGO} test --locked
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/tools/rust)

  # CLI golden row for the Rust packer: selftest (no GAP line, nine cover-ingest
  # goldens), the byte-identical sample pack (sha256 pinned against the retired
  # Python packer), the byte-identical seeded catalog pack over the JPEG cover
  # masters, check, the named budget refusal and the unchanged catalog.seed.pack
  # golden.
  add_test(NAME pica-rust-cli
    COMMAND ${CMAKE_COMMAND}
      -DBIN=${KIN_PICAPACK_BIN}
      -DSAMPLE_MASTER=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/master.sample.json
      -DSAMPLE_PACK_SHA=6fd0dbc8c1d57bf3d43869a95893a5654144ea4173a715b0a498bb3061625797
      -DSEED_JSONL=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/catalog.seed.jsonl
      -DSEED_PACK=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/catalog.seed.pack
      -DSEED_PACK_SHA=a3b960ea810391a3520a70cfe535839f783cab0448122f60eb827ded7f62d70b
      -DGOLDEN_DIR=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/cover-ingest/golden
      -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/rust/ctest_cli.cmake)
  set_tests_properties(pica-rust-cli PROPERTIES DEPENDS pica-rust)

  # CLI golden row for the Rust authoring path (`picauthor`, the JSONL master):
  # selftest green, the golden pack over catalog.seed.jsonl, the byte-identical
  # manifest + art artefacts, seed -> export == master.seed.jsonl, the full
  # seed-all -> prune -> attach -> export pipeline == catalog.seed.jsonl, and the
  # named refusals (SQLite `--db`/`migrate`/`.db`, the dropped `--online`, the
  # budget).
  add_test(NAME picauthor-cli
    COMMAND ${CMAKE_COMMAND}
      -DBIN=${KIN_PICAUTHOR_BIN}
      -DSEED_JSONL=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/catalog.seed.jsonl
      -DSEED_PACK=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/catalog.seed.pack
      -DSEED_PACK_SHA=a3b960ea810391a3520a70cfe535839f783cab0448122f60eb827ded7f62d70b
      -DSEED_MASTER=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/master.seed.jsonl
      -DMANIFEST=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/catalog.assets.json
      -DART_DIR=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/art
      -DFIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/discogs/kind-of-blue.json
      -DDISCOGS_DIR=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/discogs
      -DSELECTION=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/audio/selection.json
      -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/rust/ctest_picauthor.cmake)
  set_tests_properties(picauthor-cli PROPERTIES DEPENDS pica-rust)
endif()
