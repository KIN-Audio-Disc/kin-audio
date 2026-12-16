# catalog — kin-release-song/1, the language-neutral release/song authority.
#
# One CMake root of its own (like every engine in this repository). C has no
# part in it: the checkable form of the contract is a dependency-free Python 3
# validator and its golden fixture.
cmake_minimum_required(VERSION 3.24)

project(catalog LANGUAGES NONE)

enable_testing()

# Required, not optional: a configure without Python must fail rather than
# silently drop the only gate this engine has.
find_package(Python3 COMPONENTS Interpreter REQUIRED)

add_test(NAME catalog
  COMMAND ${Python3_EXECUTABLE} -m unittest discover -s tests -v
  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

# Discovery inserts tests/ into sys.path, so import src.validate needs the
# engine root explicitly on PYTHONPATH.
set_tests_properties(catalog PROPERTIES
  ENVIRONMENT "PYTHONPATH=${CMAKE_CURRENT_SOURCE_DIR}")
