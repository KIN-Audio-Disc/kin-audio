# Noctilio — link-all source-set check (worklist 0.4)
#
# One function, called from TWO places so the tree and the build list cannot
# drift apart silently:
#
#   1. noctilio/CMakeLists.txt, at CONFIGURE time — an unlisted source file
#      stops the configure before a single object is compiled;
#   2. tests/test_link_all.cmake, at TEST time — the same check runs inside
#      CTest so the gate is visible in the suite transcript.
#
# Why this exists: commit 3c0daec shipped a library that could not link.
# src/spectro/spectro_column.c existed on disk, defined noctilio_spectro_push,
# and was simply absent from add_library() — so libnoctilio.a compiled fine
# (a static archive does not resolve symbols) and every consumer died with
# `undefined: _noctilio_spectro_push`. One commit later (3ad8a91) added the
# file. A glob compared against the target's own SOURCES property turns that
# class of defect into a configure-time error naming the file.
#
# noc_link_all_check(<src_dir> <lib_sources...>)
#   src_dir     — absolute path to noctilio/src
#   lib_sources — the ABSOLUTE source paths the noctilio target actually builds

function(noc_link_all_check src_dir)
    set(_lib_sources ${ARGN})

    # ── Files that are legitimately NOT in the library's source list ─────
    # platform/dsp_kernels.c is #included by a backend translation unit, never
    # compiled on its own (it needs a shim header for its vector vocabulary).
    set(_included_only "platform/dsp_kernels.c")

    # The four SIMD backends each define the SAME seven exported symbols, so
    # exactly one may be linked into a given build. The other three are
    # alternatives, not omissions — but they must still EXIST, or the
    # allowance would hide a deletion.
    set(_backends
        "platform/scalar/dsp_backend.c"
        "platform/sse/dsp_backend.c"
        "platform/neon/dsp_backend.c"
        "platform/mve/dsp_backend.c")

    # ── What the tree has, and what the build claims ─────────────────────
    file(GLOB_RECURSE _tree RELATIVE "${src_dir}" "${src_dir}/*.c")
    list(SORT _tree)

    set(_built "")
    foreach(_src ${_lib_sources})
        # Relative entries are relative to the project (the parent of src/).
        get_filename_component(_abs "${_src}" ABSOLUTE BASE_DIR "${src_dir}/..")
        file(RELATIVE_PATH _rel "${src_dir}" "${_abs}")
        list(APPEND _built "${_rel}")
    endforeach()
    list(SORT _built)

    # ── 1. Every source file in the tree must be accounted for ───────────
    set(_unaccounted "")
    foreach(_f ${_tree})
        list(FIND _built "${_f}" _idx)
        if(_idx EQUAL -1)
            list(FIND _backends "${_f}" _b)
            if(NOT _f STREQUAL _included_only AND _b EQUAL -1)
                list(APPEND _unaccounted "${_f}")
            endif()
        endif()
    endforeach()
    if(_unaccounted)
        string(REPLACE ";" "\n  src/" _pretty "${_unaccounted}")
        message(FATAL_ERROR
            "LINK-ALL GATE (worklist 0.4): source file(s) present in the tree "
            "but absent from the noctilio target:\n  src/${_pretty}\n"
            "Add them to add_library(noctilio ...) in noctilio/CMakeLists.txt "
            "(this is the 3c0daec defect: a file the build never learned about).")
    endif()

    # ── 2. Every source the build names must still exist ─────────────────
    set(_missing "")
    foreach(_f ${_built})
        list(FIND _tree "${_f}" _idx)
        if(_idx EQUAL -1)
            list(APPEND _missing "${_f}")
        endif()
    endforeach()
    if(_missing)
        string(REPLACE ";" "\n  src/" _pretty "${_missing}")
        message(FATAL_ERROR
            "LINK-ALL GATE (worklist 0.4): the noctilio target lists source "
            "file(s) that do not exist:\n  src/${_pretty}")
    endif()

    # ── 3. Every alternative backend must still be on disk ───────────────
    foreach(_b ${_backends})
        list(FIND _tree "${_b}" _idx)
        if(_idx EQUAL -1)
            message(FATAL_ERROR
                "LINK-ALL GATE (worklist 0.4): SIMD backend src/${_b} is "
                "missing; the backend set is scalar|sse|neon|mve.")
        endif()
    endforeach()

    # ── 4. The included-not-compiled kernel must still be included ───────
    set(_kernel "${src_dir}/${_included_only}")
    file(STRINGS "${_kernel}" _self_guard REGEX "Included \\(never compiled")
    set(_includes 0)
    foreach(_b ${_backends})
        file(STRINGS "${src_dir}/${_b}" _inc REGEX "include.*dsp_kernels\\.c")
        if(_inc)
            math(EXPR _includes "${_includes} + 1")
        endif()
    endforeach()
    if(_self_guard AND _includes LESS 4)
        message(FATAL_ERROR
            "LINK-ALL GATE (worklist 0.4): src/${_included_only} is documented "
            "as compiled-by-inclusion, but only ${_includes}/4 backends include "
            "it. Either a backend stopped including the shared kernel or the "
            "kernel became dead code.")
    endif()

    list(LENGTH _tree _n_tree)
    list(LENGTH _built _n_built)
    message(STATUS
        "link-all gate: ${_n_tree} source files in src/, ${_n_built} in the "
        "build, 1 included-only kernel, 4 alternative backends — no drift")
endfunction()
