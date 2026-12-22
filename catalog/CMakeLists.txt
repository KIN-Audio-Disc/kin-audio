# catalog — kin-release-song/1, the language-neutral release/song authority.
#
# One CMake root of its own (like every engine in this repository). The
# checkable form is the Rust host-tool workspace under tools/rust (linked
# against the sibling kin-lib rlibs) plus its schema-drift/TS generator gate.
cmake_minimum_required(VERSION 3.24)

project(catalog LANGUAGES NONE)

enable_testing()

# Required, not optional: a configure without Python or Cargo must fail rather
# than silently drop a gate this engine has.
find_package(Python3 COMPONENTS Interpreter REQUIRED)
find_program(CARGO NAMES cargo REQUIRED)

# The Cargo workspace owns its target directory in tools/rust/.cargo/config.toml
# (catalog/build/rust, ignored); these are the debug binaries the build target
# below produces before any CTest row runs.
set(KIN_CATALOG_BIN "${CMAKE_CURRENT_SOURCE_DIR}/build/rust/debug/kin-catalog")
set(KIN_BUNDLE_BIN "${CMAKE_CURRENT_SOURCE_DIR}/build/rust/debug/kin-bundle")

# ONE build authority for the CLI binaries: `cmake --build --preset host-debug`
# builds both workspace bins here, so the CLI and Python CTest rows never rely
# on a test runner's compile side effect (and fail closed if this did not run).
# `catalog-rust` below still runs the full `cargo test --locked` suite.
add_custom_target(catalog-rust-build ALL
  COMMAND ${CARGO} build --locked --bins
  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/tools/rust
  COMMENT "Building the kin-catalog and kin-bundle CLI binaries (cargo build --locked --bins)"
  VERBATIM)

# Rust workspace: unit/integration tests, CLI parity and golden fixtures.
add_test(NAME catalog-rust
  COMMAND ${CARGO} test --locked
  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/tools/rust)

# CLI parity/golden row: the built binary validates and projects the committed
# golden fixture and reports the documented losses.
add_test(NAME catalog-rust-cli
  COMMAND ${CMAKE_COMMAND}
    -DBIN=${KIN_CATALOG_BIN}
    -DSCHEMA=${CMAKE_CURRENT_SOURCE_DIR}/schema/kin-release-song-1.json
    -DGOLDEN=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/golden/canonical-1.json
    -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}
    -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/rust/ctest_cli.cmake)

# `.kin` bundle tool row: pack/unpack/inspect/verify the committed sample
# share bundle and assert byte-identical, deterministic round-trips.
add_test(NAME bundle-tool-cli
  COMMAND ${CMAKE_COMMAND}
    -DBIN=${KIN_BUNDLE_BIN}
    -DBUNDLE=${CMAKE_CURRENT_SOURCE_DIR}/tools/rust/kin-bundle/tests/fixtures/sample-bundle
    -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}
    -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/rust/ctest_bundle.cmake)

# Python sibling-contract and TS schema-drift tests. Discovery inserts tests/
# into sys.path; KIN_CATALOG_BIN points test_sibling_contracts.py at the Rust
# validator (the single validator authority).
add_test(NAME catalog
  COMMAND ${Python3_EXECUTABLE} -m unittest discover -s tests -v
  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
set_tests_properties(catalog PROPERTIES
  ENVIRONMENT "PYTHONPATH=${CMAKE_CURRENT_SOURCE_DIR};KIN_CATALOG_BIN=${KIN_CATALOG_BIN}"
  DEPENDS catalog-rust)
set_tests_properties(catalog-rust-cli PROPERTIES DEPENDS catalog-rust)
set_tests_properties(bundle-tool-cli PROPERTIES DEPENDS catalog-rust)
